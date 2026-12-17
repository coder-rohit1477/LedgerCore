#include "ledgercore/persistence/DataDirectory.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fstream>
#include <optional>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "ledgercore/domain/DomainExceptions.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"

#include "ChangeRecord.h"
#include "DurableFile.h"
#include "PlatformFile.h"
#include "WalFormat.h"
#include "WriteAheadLog.h"

namespace ledgercore::persistence {

namespace fs = std::filesystem;

namespace {

constexpr char kLockName[] = "LOCK";
constexpr char kSnapshotPrefix[] = "snapshot-";
constexpr char kLogPrefix[] = "wal-";
constexpr char kTempSuffix[] = ".tmp";
constexpr std::size_t kSequenceDigits = 20;  // UINT64_MAX has 20 digits

std::string sequenceName(const char* prefix, std::uint64_t sequence) {
    const std::string digits = std::to_string(sequence);
    return prefix + std::string(kSequenceDigits - digits.size(), '0') + digits;
}

std::string snapshotName(std::uint64_t sequence) {
    return sequenceName(kSnapshotPrefix, sequence);
}

std::string logName(std::uint64_t sequence) {
    return sequenceName(kLogPrefix, sequence);
}

// The sequence number in name if it is exactly prefix + 20 digits.
std::optional<std::uint64_t> parseSequenceName(const std::string& name, const std::string& prefix) {
    if (name.size() != prefix.size() + kSequenceDigits || name.compare(0, prefix.size(), prefix) != 0) {
        return std::nullopt;
    }
    const char* first = name.data() + prefix.size();
    const char* last = name.data() + name.size();
    if (!std::all_of(first, last, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
        return std::nullopt;
    }
    std::uint64_t sequence = 0;
    const auto [end, error] = std::from_chars(first, last, sequence);
    if (error != std::errc() || end != last) {
        return std::nullopt;  // more than UINT64_MAX
    }
    return sequence;
}

struct Listing {
    bool hasLock = false;
    std::vector<std::uint64_t> snapshots;
    std::vector<std::uint64_t> logs;
    std::vector<fs::path> temporaries;  // leftovers of interrupted writes
};

// Everything in directory, which must hold nothing but a data directory's
// own files: anything else means it is not one, and nothing is written.
Listing listDirectory(const fs::path& directory) {
    Listing listing;
    std::error_code error;
    fs::directory_iterator it(directory, error);
    for (; !error && it != fs::directory_iterator(); it.increment(error)) {
        const std::string name = it->path().filename().u8string();
        std::string base = name;
        const bool isTemp = base.size() > sizeof(kTempSuffix) - 1
                            && base.compare(base.size() - (sizeof(kTempSuffix) - 1), std::string::npos, kTempSuffix) == 0;
        if (isTemp) {
            base.erase(base.size() - (sizeof(kTempSuffix) - 1));
        }
        const std::optional<std::uint64_t> snapshot = parseSequenceName(base, kSnapshotPrefix);
        const std::optional<std::uint64_t> log = parseSequenceName(base, kLogPrefix);
        std::error_code typeError;
        const bool isFile = it->is_regular_file(typeError) && !typeError;
        if (isFile && !isTemp && name == kLockName) {
            listing.hasLock = true;
        } else if (isFile && isTemp && (snapshot || log)) {
            listing.temporaries.push_back(it->path());
        } else if (isFile && snapshot) {
            listing.snapshots.push_back(*snapshot);
        } else if (isFile && log) {
            listing.logs.push_back(*log);
        } else {
            throw PersistenceException(directory.u8string() + " is not a LedgerCore data directory: it contains '"
                                       + name + "'");
        }
    }
    if (error) {
        throw PersistenceException("cannot list data directory " + directory.u8string() + ": " + error.message());
    }
    return listing;
}

void removeQuietly(const fs::path& path) noexcept {
    std::error_code ignored;
    fs::remove(path, ignored);
}

// A mutex granted strictly in the order lock() was called: each waiter
// waits on its own condition variable, and unlock() hands the mutex
// directly to the longest waiter, so no thread can be overtaken
// indefinitely (std::mutex makes no such promise, and under contention a
// thread that releases it usually takes it straight back).
class FifoMutex {
public:
    void lock() {
        std::unique_lock<std::mutex> guard(mutex_);
        if (!held_ && waiters_.empty()) {
            held_ = true;
            return;
        }
        std::condition_variable myTurn;
        waiters_.push_back(&myTurn);
        myTurn.wait(guard, [&] { return !held_ && waiters_.front() == &myTurn; });
        waiters_.pop_front();
        held_ = true;
    }

    void unlock() {
        const std::lock_guard<std::mutex> guard(mutex_);
        held_ = false;
        if (!waiters_.empty()) {
            waiters_.front()->notify_one();
        }
    }

private:
    std::mutex mutex_;
    std::deque<std::condition_variable*> waiters_;
    bool held_ = false;
};

// A change made to the working copy, waiting to be written and synced.
struct PendingRecord {
    std::uint64_t sequence;
    std::string payload;
};

} // namespace

struct DataDirectory::Pipeline {
    FifoMutex turns;  // one change at a time, in arrival order

    std::mutex mutex;  // guards everything below
    std::condition_variable committed;
    std::vector<PendingRecord> pending;  // queued, in sequence order, not yet written
    std::uint64_t queued = 0;            // the last change queued (made to the working copy)
    std::uint64_t durable = 0;           // the last change durable and in the durable copy
    bool syncing = false;                // a leader is writing, syncing and replaying
    bool failed = false;                 // a write, sync, or replay failed: no more of them
};

// The turn: the only change being checked, made to the working copy, and
// queued.
class DataDirectory::Turn {
public:
    explicit Turn(Pipeline& pipeline) : pipeline_(pipeline) { pipeline_.turns.lock(); }
    ~Turn() { pipeline_.turns.unlock(); }
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;
    Turn(Turn&&) = delete;
    Turn& operator=(Turn&&) = delete;

private:
    Pipeline& pipeline_;
};

// ---------------------------------------------------------------------
// Opening and recovery
// ---------------------------------------------------------------------

DataDirectory::DataDirectory(fs::path directory, std::unique_ptr<detail::LockedFile> lock)
    : directory_(std::move(directory)), lock_(std::move(lock)), pipeline_(std::make_unique<Pipeline>()) {}

DataDirectory::~DataDirectory() = default;

std::unique_ptr<DataDirectory> DataDirectory::open(const fs::path& directory, const domain::Currency& currencyIfNew,
                                                   Clock clock) {
    std::error_code error;
    const bool existed = fs::exists(directory, error);
    if (error) {
        throw PersistenceException("cannot access data directory " + directory.u8string() + ": " + error.message());
    }
    if (!existed) {
        fs::create_directories(directory, error);
        if (error) {
            throw PersistenceException("cannot create data directory " + directory.u8string() + ": "
                                       + error.message());
        }
        // The new directory's own entry, in its parent.
        const fs::path parent = fs::absolute(directory).parent_path();
        detail::syncDirectory(parent);
    } else if (!fs::is_directory(directory, error)) {
        throw PersistenceException(directory.u8string() + " is not a directory");
    }

    // Checked before LOCK is created, so a directory that is not a data
    // directory is left exactly as it was.
    const Listing unlocked = listDirectory(directory);
    const fs::path lockPath = directory / kLockName;
    if (!unlocked.hasLock) {
        std::ofstream create(lockPath, std::ios::binary | std::ios::app);
        if (!create) {
            throw PersistenceException("cannot create " + lockPath.u8string());
        }
    }
    auto lock = std::make_unique<detail::LockedFile>(lockPath);  // throws if another process holds it

    std::unique_ptr<DataDirectory> opened(new DataDirectory(directory, std::move(lock)));
    opened->clock_ = clock ? std::move(clock) : Clock([] { return std::chrono::system_clock::now(); });

    // Listed again under the lock: until now another process could have
    // been changing the directory.
    Listing listing = listDirectory(directory);
    for (const fs::path& temporary : listing.temporaries) {
        removeQuietly(temporary);  // never part of the ledger: the write it belonged to did not finish
    }

    if (listing.snapshots.empty()) {
        if (!listing.logs.empty()) {
            throw WalCorruptionException(directory.u8string() + " has a write-ahead log but no snapshot");
        }
        // A new data directory: the empty ledger, as of change 0.
        const domain::ChartOfAccounts emptyChart;
        const ledger::Ledger emptyLedger(currencyIfNew);
        const computed::ComputedAccountRegistry emptyRegistry;
        save(emptyChart, emptyLedger, emptyRegistry, directory / snapshotName(0));
        listing.snapshots.push_back(0);
    }

    // The newest snapshot, and the log of every change after it.
    const std::uint64_t snapshotSequence = *std::max_element(listing.snapshots.begin(), listing.snapshots.end());
    if (snapshotSequence == UINT64_MAX) {
        throw WalCorruptionException(directory.u8string() + " has a snapshot after the last possible change");
    }
    const std::uint64_t firstLogged = snapshotSequence + 1;
    for (const std::uint64_t log : listing.logs) {
        if (log > firstLogged) {
            throw WalCorruptionException(directory.u8string() + " has " + logName(log) + " but its newest snapshot is "
                                         + snapshotName(snapshotSequence) + ": the changes in between are missing");
        }
    }

    // Two identical copies: see "Threads and group commit" in the header.
    const fs::path snapshotPath = directory / snapshotName(snapshotSequence);
    opened->durable_ = load(snapshotPath);
    opened->working_ = load(snapshotPath);
    opened->snapshotSequence_.store(snapshotSequence, std::memory_order_release);

    // A checkpoint can stop after writing its snapshot but before
    // creating the next log; then there are no changes after it yet.
    const fs::path logPath = directory / logName(firstLogged);
    if (std::find(listing.logs.begin(), listing.logs.end(), firstLogged) == listing.logs.end()) {
        detail::createWal(logPath, firstLogged);
    }
    detail::RecoveredWal recovered = detail::openWal(logPath);
    if (recovered.firstSequence != firstLogged) {
        throw WalCorruptionException(logPath.u8string() + " starts at change " + std::to_string(recovered.firstSequence)
                                     + ", not change " + std::to_string(firstLogged) + " as its name says");
    }
    for (const detail::WalRecord& record : recovered.records) {
        try {
            for (LoadedSession* copy : {&opened->durable_, &opened->working_}) {
                detail::applyChange(record.payload, *copy->chart, *copy->ledger, *copy->computedAccounts);
            }
        } catch (const PersistenceException& e) {
            throw WalCorruptionException("change " + std::to_string(record.sequence) + " in " + logPath.u8string()
                                         + " cannot be replayed: " + e.what());
        } catch (const LedgerException& e) {
            throw WalCorruptionException("change " + std::to_string(record.sequence) + " in " + logPath.u8string()
                                         + " cannot be replayed: " + e.what());
        }
    }
    opened->log_ = std::move(recovered.log);
    const std::uint64_t last = opened->log_->nextSequence() - 1;
    opened->pipeline_->queued = last;
    opened->pipeline_->durable = last;
    opened->durableSequence_.store(last, std::memory_order_release);
    opened->replayedChanges_ = recovered.records.size();
    opened->discardedTailBytes_ = recovered.discardedTailBytes;

    // Files a checkpoint superseded but stopped before removing.
    for (const std::uint64_t snapshot : listing.snapshots) {
        if (snapshot < snapshotSequence) {
            removeQuietly(directory / snapshotName(snapshot));
        }
    }
    for (const std::uint64_t log : listing.logs) {
        if (log < firstLogged) {
            removeQuietly(directory / logName(log));
        }
    }
    return opened;
}

// ---------------------------------------------------------------------
// Changes
// ---------------------------------------------------------------------

void DataDirectory::ensureUsable() const {
    if (isBroken()) {
        throw PersistenceException("data directory " + directory_.u8string()
                                   + " refuses changes after an earlier failure; reopen it to recover");
    }
}

void DataDirectory::fail() noexcept {
    broken_.store(true, std::memory_order_release);
    {
        const std::lock_guard<std::mutex> guard(pipeline_->mutex);
        pipeline_->failed = true;
    }
    pipeline_->committed.notify_all();
}

std::uint64_t DataDirectory::lastQueued() const {
    const std::lock_guard<std::mutex> guard(pipeline_->mutex);
    return pipeline_->queued;
}

template <typename Apply>
std::uint64_t DataDirectory::applyThenQueue(std::string record, Apply&& apply) {
    // Refused here, during the turn, so a change the log cannot take is
    // rejected like any other, without stopping the directory.
    if (record.size() > detail::kMaxWalPayloadSize) {
        throw PersistenceException("write-ahead log record of " + std::to_string(record.size())
                                   + " bytes exceeds the maximum of " + std::to_string(detail::kMaxWalPayloadSize));
    }
    const std::uint64_t sequence = lastQueued() + 1;
    if (sequence == 0) {
        throw PersistenceException("data directory " + directory_.u8string() + " has used every sequence number");
    }
    // Every change is all-or-nothing: if this throws, the working copy is
    // unchanged and nothing is queued.
    std::forward<Apply>(apply)();
    try {
        const std::lock_guard<std::mutex> guard(pipeline_->mutex);
        pipeline_->pending.push_back(PendingRecord{sequence, std::move(record)});
        pipeline_->queued = sequence;
    } catch (...) {
        fail();  // made to the working copy but not queued: the copies have diverged
        throw;
    }
    return sequence;
}

void DataDirectory::waitUntilDurable(std::uint64_t sequence) {
    Pipeline& pipeline = *pipeline_;
    std::unique_lock<std::mutex> guard(pipeline.mutex);
    while (pipeline.durable < sequence) {
        if (pipeline.failed) {
            throw PersistenceException("data directory " + directory_.u8string()
                                       + " failed before this change was durable: whether it was made is unknown; "
                                         "reopen the directory to recover");
        }
        if (pipeline.syncing) {
            pipeline.committed.wait(guard);
            continue;
        }

        // Lead: write every change queued so far, then one sync for all.
        pipeline.syncing = true;
        const std::uint64_t target = pipeline.queued;
        std::vector<PendingRecord> batch = std::move(pipeline.pending);
        pipeline.pending.clear();
        guard.unlock();

        std::exception_ptr failure;
        try {
            // Written here, by the leader, not during each change's turn: on
            // some file systems (APFS with F_FULLFSYNC) a write to the log
            // waits for a sync of it in progress, which would stall every
            // turn behind it for the length of a sync.
            std::vector<std::string_view> payloads;
            payloads.reserve(batch.size());
            for (const PendingRecord& record : batch) {
                payloads.emplace_back(record.payload);
            }
            const std::uint64_t first = log_->writeAll(payloads);
            if (!batch.empty() && first != batch.front().sequence) {
                throw std::logic_error("the log numbered change " + std::to_string(batch.front().sequence) + " as "
                                       + std::to_string(first));
            }
            log_->sync();
            syncCount_.fetch_add(1, std::memory_order_acq_rel);
            // Durable: now readers may see it. They wait only for this
            // replay into the durable copy, never for the write or sync.
            const std::unique_lock<std::shared_mutex> exclusive(stateMutex_);
            for (const PendingRecord& record : batch) {
                try {
                    detail::applyChange(record.payload, *durable_.chart, *durable_.ledger,
                                        *durable_.computedAccounts);
                } catch (const std::exception& e) {
                    // Made to the working copy but not reproducible from its
                    // record: a defect, never a request's fault.
                    throw PersistenceException("change " + std::to_string(record.sequence)
                                               + " is durable but could not be replayed into the ledger: "
                                               + e.what());
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }

        guard.lock();
        pipeline.syncing = false;
        if (failure) {
            pipeline.failed = true;
            broken_.store(true, std::memory_order_release);
            pipeline.committed.notify_all();
            std::rethrow_exception(failure);
        }
        pipeline.durable = target;
        durableSequence_.store(target, std::memory_order_release);
        pipeline.committed.notify_all();
    }
}

const domain::Account& DataDirectory::durableAccount(const domain::AccountCode& code) const {
    const auto readLock = lockForReading();
    const domain::Account* account = durable_.chart->findByCode(code);
    if (account == nullptr) {
        throw std::logic_error("account " + code.value() + " is durable but missing from the ledger");
    }
    return *account;  // accounts are never removed, so this stays valid
}

const domain::Account& DataDirectory::addRootAccount(domain::AccountCode code, std::string name,
                                                     domain::AccountType type) {
    const domain::AccountCode added = code;
    std::uint64_t sequence = 0;
    {
        const Turn turn(*pipeline_);
        ensureUsable();
        domain::ChartOfAccounts& chart = *working_.chart;
        chart.checkCanAddRootAccount(code, name);
        std::string record = detail::encodeRootAccount(code, name, type);
        sequence = applyThenQueue(std::move(record), [&] { chart.addRootAccount(std::move(code), std::move(name), type); });
    }
    waitUntilDurable(sequence);
    return durableAccount(added);
}

const domain::Account& DataDirectory::addChildAccount(const domain::Account& parent, domain::AccountCode code,
                                                      std::string name) {
    {
        // parent must be one of chart()'s accounts: refused exactly as
        // posting::addChildAccount() refuses a parent from another chart.
        const auto readLock = lockForReading();
        if (durable_.chart->findById(parent.id()) != &parent) {
            durable_.chart->checkCanAddChildAccount(parent, code, name);
            throw std::logic_error("ChartOfAccounts::checkCanAddChildAccount() accepted a parent from another chart");
        }
    }
    return addChildAccount(parent.code(), std::move(code), std::move(name));
}

const domain::Account& DataDirectory::addChildAccount(const domain::AccountCode& parentCode, domain::AccountCode code,
                                                      std::string name) {
    const domain::AccountCode added = code;
    std::uint64_t sequence = 0;
    {
        const Turn turn(*pipeline_);
        ensureUsable();
        domain::ChartOfAccounts& chart = *working_.chart;
        domain::Account* parent = chart.findByCode(parentCode);
        if (parent == nullptr) {
            throw posting::AccountNotFoundException("No account found with code " + parentCode.value());
        }
        posting::checkCanAddChildAccount(chart, *working_.ledger, *parent, code, name);
        std::string record = detail::encodeChildAccount(parentCode, code, name);
        sequence = applyThenQueue(std::move(record), [&] {
            posting::addChildAccount(chart, *working_.ledger, *parent, std::move(code), std::move(name));
        });
    }
    waitUntilDurable(sequence);
    return durableAccount(added);
}

ledger::PostingId DataDirectory::post(const domain::JournalEntry& entry) {
    return submit(entry, ledger::PostingMetadata{}).id;
}

posting::PostingOutcome DataDirectory::submit(const domain::JournalEntry& entry,
                                              const ledger::PostingMetadata& metadata) {
    return submit([&](const domain::ChartOfAccounts&, const ledger::Ledger&) {
        return PostingRequest{entry, metadata};
    });
}

posting::PostingOutcome DataDirectory::submit(const BuildPosting& build) {
    std::optional<posting::PostingOutcome> outcome;
    std::uint64_t durableAfter = 0;
    {
        const Turn turn(*pipeline_);
        ensureUsable();
        const PostingRequest request = build(*working_.chart, *working_.ledger);
        if (request.metadata.recordedAt.has_value()) {
            throw std::invalid_argument("DataDirectory::submit: recordedAt is the directory's to set, not the caller's");
        }
        if (const std::optional<ledger::PostingId> earlier =
                posting::findReplay(request.entry, request.metadata, *working_.ledger)) {
            // The earlier posting may itself be waiting for its sync: answer
            // only once everything queued so far is durable.
            outcome = posting::PostingOutcome{*earlier, /*replayed=*/true};
            durableAfter = lastQueued();
        } else {
            ledger::PostingMetadata recorded = request.metadata;
            recorded.recordedAt = working_.ledger->nextRecordedAt(clock_());
            posting::PreparedPosting prepared =
                posting::prepare(request.entry, recorded, *working_.chart, *working_.ledger);
            std::string record = detail::encodeJournalEntry(request.entry, recorded, *working_.chart);
            durableAfter = applyThenQueue(std::move(record), [&] {
                outcome = posting::PostingOutcome{
                    posting::commit(std::move(prepared), *working_.chart, *working_.ledger), /*replayed=*/false};
            });
        }
    }
    waitUntilDurable(durableAfter);
    if (!outcome.has_value()) {
        throw std::logic_error("DataDirectory::submit: a request was neither replayed nor posted");
    }
    return *outcome;
}

void DataDirectory::defineAccountingPeriod(const domain::Period& period) {
    std::uint64_t sequence = 0;
    {
        const Turn turn(*pipeline_);
        ensureUsable();
        working_.ledger->checkCanDefineAccountingPeriod(period);
        sequence = applyThenQueue(detail::encodeDefinePeriod(period),
                                  [&] { working_.ledger->defineAccountingPeriod(period); });
    }
    waitUntilDurable(sequence);
}

void DataDirectory::closeAccountingPeriod(const domain::Period& period) {
    std::uint64_t sequence = 0;
    {
        const Turn turn(*pipeline_);
        ensureUsable();
        working_.ledger->checkCanCloseAccountingPeriod(period);
        sequence = applyThenQueue(detail::encodeClosePeriod(period),
                                  [&] { working_.ledger->closeAccountingPeriod(period); });
    }
    waitUntilDurable(sequence);
}

void DataDirectory::defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource) {
    std::uint64_t sequence = 0;
    {
        const Turn turn(*pipeline_);
        ensureUsable();
        working_.computedAccounts->checkCanDefine(name, formulaSource);
        std::string record = detail::encodeComputedDefinition(name, formulaSource);
        sequence = applyThenQueue(std::move(record), [&] {
            working_.computedAccounts->define(std::move(name), std::move(formulaSource));
        });
    }
    waitUntilDurable(sequence);
}

// ---------------------------------------------------------------------
// Checkpoints
// ---------------------------------------------------------------------

bool DataDirectory::checkpoint() {
    // Holding the turn, no change can start; once every change queued is
    // durable, the two copies are identical and nothing uses the log.
    const Turn turn(*pipeline_);
    ensureUsable();
    waitUntilDurable(lastQueued());
    const std::uint64_t last = lastChange();
    const std::uint64_t previous = lastCheckpoint();
    if (last == previous) {
        return false;
    }

    const fs::path snapshotPath = directory_ / snapshotName(last);
    try {
        const auto readLock = lockForReading();
        save(*durable_.chart, *durable_.ledger, *durable_.computedAccounts, snapshotPath);
    } catch (...) {
        // Once snapshot-<last> exists, opening takes it as the newest
        // snapshot and this log as superseded: nothing more may be
        // appended to it. (If it does not exist, nothing has changed.)
        std::error_code error;
        if (fs::exists(snapshotPath, error) || error) {
            fail();
        }
        throw;
    }

    std::unique_ptr<detail::WriteAheadLog> nextLog;
    try {
        const fs::path nextLogPath = directory_ / logName(last + 1);
        detail::createWal(nextLogPath, last + 1);
        nextLog = std::move(detail::openWal(nextLogPath).log);
    } catch (...) {
        fail();  // as above: the snapshot exists
        throw;
    }

    log_ = std::move(nextLog);  // closes the superseded log (Windows cannot remove an open file)
    snapshotSequence_.store(last, std::memory_order_release);
    // Superseded. A file not removed here is removed by the next open.
    removeQuietly(directory_ / logName(previous + 1));
    removeQuietly(directory_ / snapshotName(previous));
    return true;
}

} // namespace ledgercore::persistence

#include "ledgercore/persistence/DataDirectory.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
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

#include "ChangeRecord.h"
#include "DurableFile.h"
#include "PlatformFile.h"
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

} // namespace

// ---------------------------------------------------------------------
// Opening and recovery
// ---------------------------------------------------------------------

DataDirectory::DataDirectory(fs::path directory, std::unique_ptr<detail::LockedFile> lock)
    : directory_(std::move(directory)), lock_(std::move(lock)) {}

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

    opened->state_ = load(directory / snapshotName(snapshotSequence));
    opened->snapshotSequence_ = snapshotSequence;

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
            detail::applyChange(record.payload, *opened->state_.chart, *opened->state_.ledger,
                                *opened->state_.computedAccounts);
        } catch (const PersistenceException& e) {
            throw WalCorruptionException("change " + std::to_string(record.sequence) + " in " + logPath.u8string()
                                         + " cannot be replayed: " + e.what());
        } catch (const LedgerException& e) {
            throw WalCorruptionException("change " + std::to_string(record.sequence) + " in " + logPath.u8string()
                                         + " cannot be replayed: " + e.what());
        }
    }
    opened->log_ = std::move(recovered.log);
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

std::uint64_t DataDirectory::lastChange() const noexcept {
    return log_->nextSequence() - 1;
}

void DataDirectory::ensureUsable() const {
    if (broken_) {
        throw PersistenceException("data directory " + directory_.u8string()
                                   + " refuses changes after an earlier failure; reopen it to recover");
    }
}

template <typename Apply>
decltype(auto) DataDirectory::logThenApply(const std::string& record, Apply&& apply) {
    ensureUsable();
    try {
        log_->append(record);
    } catch (...) {
        // An oversized record leaves the log usable; a failed write or
        // sync leaves its outcome unknown.
        broken_ = log_->isBroken();
        throw;
    }
    try {
        // Durable from here on, so readers may now see it: they wait only
        // for the in-memory step, never for the sync above.
        const std::unique_lock<std::shared_mutex> exclusive(stateMutex_);
        return apply();
    } catch (...) {
        broken_ = true;  // logged but not made: the ledger is behind its log
        throw;
    }
}

const domain::Account& DataDirectory::addRootAccount(domain::AccountCode code, std::string name,
                                                     domain::AccountType type) {
    ensureUsable();
    domain::ChartOfAccounts& chart = *state_.chart;
    chart.checkCanAddRootAccount(code, name);
    const std::string record = detail::encodeRootAccount(code, name, type);
    return logThenApply(record, [&]() -> const domain::Account& {
        return chart.addRootAccount(std::move(code), std::move(name), type);
    });
}

const domain::Account& DataDirectory::addChildAccount(const domain::Account& parent, domain::AccountCode code,
                                                      std::string name) {
    ensureUsable();
    domain::ChartOfAccounts& chart = *state_.chart;
    posting::checkCanAddChildAccount(chart, *state_.ledger, parent, code, name);
    // The check established that parent belongs to chart, so this finds
    // parent itself -- the chart's own, mutable Account.
    domain::Account* owned = chart.findByCode(parent.code());
    if (owned != &parent) {
        throw std::logic_error("posting::checkCanAddChildAccount() accepted a parent from another chart");
    }
    const std::string record = detail::encodeChildAccount(parent.code(), code, name);
    return logThenApply(record, [&]() -> const domain::Account& {
        return posting::addChildAccount(chart, *state_.ledger, *owned, std::move(code), std::move(name));
    });
}

ledger::PostingId DataDirectory::post(const domain::JournalEntry& entry) {
    return submit(entry, ledger::PostingMetadata{}).id;
}

posting::PostingOutcome DataDirectory::submit(const domain::JournalEntry& entry,
                                              const ledger::PostingMetadata& metadata) {
    ensureUsable();
    if (metadata.recordedAt.has_value()) {
        throw std::invalid_argument("DataDirectory::submit: recordedAt is the directory's to set, not the caller's");
    }
    if (const std::optional<ledger::PostingId> earlier = posting::findReplay(entry, metadata, *state_.ledger)) {
        return posting::PostingOutcome{*earlier, /*replayed=*/true};
    }
    ledger::PostingMetadata recorded = metadata;
    recorded.recordedAt = state_.ledger->nextRecordedAt(clock_());
    posting::PreparedPosting prepared = posting::prepare(entry, recorded, *state_.chart, *state_.ledger);
    const std::string record = detail::encodeJournalEntry(entry, recorded, *state_.chart);
    const ledger::PostingId id = logThenApply(
        record, [&] { return posting::commit(std::move(prepared), *state_.chart, *state_.ledger); });
    return posting::PostingOutcome{id, /*replayed=*/false};
}

void DataDirectory::defineAccountingPeriod(const domain::Period& period) {
    ensureUsable();
    state_.ledger->checkCanDefineAccountingPeriod(period);
    logThenApply(detail::encodeDefinePeriod(period), [&] { state_.ledger->defineAccountingPeriod(period); });
}

void DataDirectory::closeAccountingPeriod(const domain::Period& period) {
    ensureUsable();
    state_.ledger->checkCanCloseAccountingPeriod(period);
    logThenApply(detail::encodeClosePeriod(period), [&] { state_.ledger->closeAccountingPeriod(period); });
}

void DataDirectory::defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource) {
    ensureUsable();
    state_.computedAccounts->checkCanDefine(name, formulaSource);
    const std::string record = detail::encodeComputedDefinition(name, formulaSource);
    logThenApply(record, [&] { state_.computedAccounts->define(std::move(name), std::move(formulaSource)); });
}

// ---------------------------------------------------------------------
// Checkpoints
// ---------------------------------------------------------------------

bool DataDirectory::checkpoint() {
    ensureUsable();
    const std::uint64_t last = lastChange();
    if (last == snapshotSequence_) {
        return false;
    }

    const fs::path snapshotPath = directory_ / snapshotName(last);
    try {
        save(*state_.chart, *state_.ledger, *state_.computedAccounts, snapshotPath);
    } catch (...) {
        // Once snapshot-<last> exists, opening takes it as the newest
        // snapshot and this log as superseded: nothing more may be
        // appended to it. (If it does not exist, nothing has changed.)
        std::error_code error;
        if (fs::exists(snapshotPath, error) || error) {
            broken_ = true;
        }
        throw;
    }

    std::unique_ptr<detail::WriteAheadLog> nextLog;
    try {
        const fs::path nextLogPath = directory_ / logName(last + 1);
        detail::createWal(nextLogPath, last + 1);
        nextLog = std::move(detail::openWal(nextLogPath).log);
    } catch (...) {
        broken_ = true;  // as above: the snapshot exists
        throw;
    }

    const std::uint64_t previous = snapshotSequence_;
    log_ = std::move(nextLog);  // closes the superseded log (Windows cannot remove an open file)
    snapshotSequence_ = last;
    // Superseded. A file not removed here is removed by the next open.
    removeQuietly(directory_ / logName(previous + 1));
    removeQuietly(directory_ / snapshotName(previous));
    return true;
}

} // namespace ledgercore::persistence

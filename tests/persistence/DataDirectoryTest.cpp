// DataDirectory: a ledger kept as a snapshot plus a write-ahead log, where
// every change is durable once it returns. What these tests pin down:
//   - opening creates and initializes a new or empty directory, and
//     refuses (without touching it) one holding anything else;
//   - every kind of change survives reopening, and a rejected change is
//     never logged;
//   - checkpoints rotate the files without changing the ledger, and every
//     point at which a checkpoint can be interrupted recovers correctly;
//   - a retried posting request is answered, not logged, before and
//     after reopening, and reversals are kept;
//   - inconsistent directories (a missing range of changes, a log without
//     a snapshot, a snapshot after the last possible change, a logged
//     change that cannot be replayed) are refused, as are file names that
//     are almost its own;
//   - a checkpoint that fails before its snapshot exists leaves the
//     directory usable; one that fails after it stops the directory;
//   - a torn final record is removed, and after a real write failure the
//     directory refuses changes until reopened.
// Killing a process that is making changes is tested end to end, on the
// real CLI binary, in the CLI tests.

#include <gtest/gtest.h>

#include <algorithm>
#include <thread>
#include <mutex>
#include <map>
#include <iostream>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "ledgercore/closing/ClosingEngine.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/persistence/SessionStore.h"
#include "TestPlatform.h"

#include "SnapshotStream.h"
#include "PlatformFile.h"
#include "WalFormat.h"
#include "WriteAheadLog.h"

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

namespace {

namespace fs = std::filesystem;
using ledgercore::domain::Account;
using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountType;
using ledgercore::domain::Currency;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::domain::Period;
using ledgercore::formula::ComputedAccountName;
using ledgercore::persistence::DataDirectory;
using ledgercore::persistence::PersistenceException;
using ledgercore::persistence::WalCorruptionException;

constexpr std::int64_t kJan1st2026 = 1767225600;
constexpr std::int64_t kDay = 86400;

std::chrono::system_clock::time_point day(std::int64_t n) {
    return std::chrono::system_clock::time_point{} + std::chrono::seconds(kJan1st2026 + n * kDay);
}

Money usd(std::int64_t cents) {
    return Money::ofMinorUnits(cents, Currency("USD"));
}

std::string snapshotOf(const DataDirectory& data) {
    std::ostringstream out;
    ledgercore::persistence::detail::writeSnapshot(out, data.chart(), data.ledger(), data.computedAccounts());
    return out.str();
}

std::string sequenceName(const std::string& prefix, std::uint64_t sequence) {
    const std::string digits = std::to_string(sequence);
    return prefix + std::string(20 - digits.size(), '0') + digits;
}

std::string snapshotFile(std::uint64_t sequence) {
    return sequenceName("snapshot-", sequence);
}

std::string logFile(std::uint64_t sequence) {
    return sequenceName("wal-", sequence);
}

std::set<std::string> filesIn(const fs::path& directory) {
    std::set<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory)) {
        names.insert(entry.path().filename().u8string());
    }
    return names;
}

void writeRawFile(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

class DataDirectoryTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_datadir");
        path_ = root_ / "ledger";
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    std::unique_ptr<DataDirectory> open(const Currency& currencyIfNew = Currency("USD")) {
        return DataDirectory::open(path_, currencyIfNew);
    }

    fs::path root_;
    fs::path path_;
};

// ---------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------

TEST_F(DataDirectoryTest, AMissingDirectoryIsCreatedWithAnEmptyLedger) {
    const auto data = open(Currency("EUR"));
    EXPECT_EQ(filesIn(path_), (std::set<std::string>{"LOCK", snapshotFile(0), logFile(1)}));
    EXPECT_TRUE(data->chart().rootAccounts().empty());
    EXPECT_EQ(data->ledger().currency().code(), "EUR");
    EXPECT_EQ(data->lastChange(), 0u);
    EXPECT_EQ(data->lastCheckpoint(), 0u);
    EXPECT_EQ(data->replayedChanges(), 0u);
}

TEST_F(DataDirectoryTest, AnEmptyDirectoryIsInitialized) {
    fs::create_directory(path_);
    const auto data = open();
    EXPECT_EQ(filesIn(path_), (std::set<std::string>{"LOCK", snapshotFile(0), logFile(1)}));
}

TEST_F(DataDirectoryTest, ADirectoryHoldingAnythingElseIsRefusedAndLeftUntouched) {
    fs::create_directory(path_);
    writeRawFile(path_ / "notes.txt", "mine");
    EXPECT_THROW(open(), PersistenceException);
    EXPECT_EQ(filesIn(path_), (std::set<std::string>{"notes.txt"}));

    const fs::path file = root_ / "a-file";
    writeRawFile(file, "x");
    EXPECT_THROW(DataDirectory::open(file, Currency("USD")), PersistenceException);
}

TEST_F(DataDirectoryTest, ADirectoryIsHeldExclusivelyWhileOpen) {
    {
        const auto first = open();
        EXPECT_THROW(open(), PersistenceException);
    }
    EXPECT_NO_THROW(open());
}

// Only exactly prefix + 20 digits, within 64 bits, names one of its files.
TEST_F(DataDirectoryTest, NamesThatAreAlmostItsOwnAreRefused) {
    for (const std::string name : {"snapshot-0000000000000000000a", "wal-99999999999999999999",
                                   "snapshot-1", "wal-000000000000000000001"}) {
        SCOPED_TRACE(name);
        fs::remove_all(path_);
        fs::create_directory(path_);
        writeRawFile(path_ / name, "x");
        EXPECT_THROW(open(), PersistenceException);
        EXPECT_EQ(filesIn(path_), (std::set<std::string>{name}));
    }
}

TEST_F(DataDirectoryTest, ADirectoryThatCannotBeCreatedIsReported) {
    writeRawFile(root_ / "a-file", "x");
    EXPECT_THROW(DataDirectory::open(root_ / "a-file" / "ledger", Currency("USD")), PersistenceException);
}

// ---------------------------------------------------------------------
// Changes
// ---------------------------------------------------------------------

TEST_F(DataDirectoryTest, EveryKindOfChangeSurvivesReopening) {
    std::string before;
    {
        const auto data = open();
        const Account& assets = data->addRootAccount(AccountCode("1000"), "Assets", AccountType::Asset);
        const Account& cash = data->addChildAccount(assets, AccountCode("1010"), "Cash \"main\"");
        const Account& equity = data->addRootAccount(AccountCode("3000"), "Retained earnings", AccountType::Equity);
        const Account& sales = data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        const Period january(day(0), day(31));
        data->defineAccountingPeriod(january);
        data->defineAccountingPeriod(Period(day(31), day(59)));
        EXPECT_EQ(data->post(JournalEntry::create(day(4), "Sale\nwith a second line",
                                                  {JournalEntryLine::debit(cash.id(), usd(1234)),
                                                   JournalEntryLine::credit(sales.id(), usd(1234))}))
                      .value(),
                  1u);
        const auto plan = ledgercore::closing::planClosing(data->chart(), data->ledger(), equity.id(), day(31));
        EXPECT_EQ(data->post(plan.entry).value(), 2u);
        data->closeAccountingPeriod(january);
        data->defineComputedAccount(ComputedAccountName("Net"), "#4000 * 1");
        EXPECT_EQ(data->lastChange(), 10u);
        before = snapshotOf(*data);
    }

    const auto reopened = open(Currency("EUR"));  // the currency is only for a new directory
    EXPECT_EQ(snapshotOf(*reopened), before);
    EXPECT_EQ(reopened->replayedChanges(), 10u);
    EXPECT_EQ(reopened->lastChange(), 10u);
    EXPECT_EQ(reopened->discardedTailBytes(), 0u);
    // The closed period is enforced after recovery.
    const Account& cash = *reopened->chart().findByCode(AccountCode("1010"));
    const Account& sales = *reopened->chart().findByCode(AccountCode("4000"));
    EXPECT_ANY_THROW(reopened->post(JournalEntry::create(
        day(5), "Too late", {JournalEntryLine::debit(cash.id(), usd(1)), JournalEntryLine::credit(sales.id(), usd(1))})));
}

TEST_F(DataDirectoryTest, ARejectedChangeIsNeverLogged) {
    const auto data = open();
    const Account& cash = data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    const Account& sales = data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
    data->defineAccountingPeriod(Period(day(0), day(31)));
    data->defineComputedAccount(ComputedAccountName("Net"), "#4000");
    const auto logSize = fs::file_size(path_ / logFile(1));
    const std::string state = snapshotOf(*data);

    constexpr std::int64_t kDaysBefore1900 = -50000;  // 1889
    EXPECT_ANY_THROW(data->addRootAccount(AccountCode("1000"), "Duplicate", AccountType::Asset));
    EXPECT_ANY_THROW(data->addRootAccount(AccountCode("1100"), "", AccountType::Asset));
    EXPECT_THROW(data->addRootAccount(AccountCode("11 00"), "Unrepresentable", AccountType::Asset), PersistenceException);
    EXPECT_ANY_THROW(data->post(JournalEntry::create(
        day(1), "Unbalanced", {JournalEntryLine::debit(cash.id(), usd(2)), JournalEntryLine::credit(sales.id(), usd(1))})));
    EXPECT_THROW(data->post(JournalEntry::create(day(kDaysBefore1900), "Before 1900",
                                                 {JournalEntryLine::debit(cash.id(), usd(1)),
                                                  JournalEntryLine::credit(sales.id(), usd(1))})),
                 PersistenceException);
    EXPECT_ANY_THROW(data->defineAccountingPeriod(Period(day(30), day(40))));
    EXPECT_ANY_THROW(data->closeAccountingPeriod(Period(day(31), day(59))));
    EXPECT_ANY_THROW(data->defineComputedAccount(ComputedAccountName("Net"), "#4000"));
    EXPECT_ANY_THROW(data->defineComputedAccount(ComputedAccountName("Broken"), "#4000 +"));
    EXPECT_THROW(data->post(JournalEntry::create(day(1), std::string(17 * 1024 * 1024, 'x'),
                                                 {JournalEntryLine::debit(cash.id(), usd(1)),
                                                  JournalEntryLine::credit(sales.id(), usd(1))})),
                 PersistenceException);  // larger than a log record may be

    EXPECT_EQ(fs::file_size(path_ / logFile(1)), logSize);
    EXPECT_EQ(data->lastChange(), 4u);
    EXPECT_EQ(snapshotOf(*data), state);
    EXPECT_FALSE(data->isBroken());
    EXPECT_NO_THROW(data->addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset));
    EXPECT_EQ(data->lastChange(), 5u);
}

// ---------------------------------------------------------------------
// Checkpoints
// ---------------------------------------------------------------------

TEST_F(DataDirectoryTest, ACheckpointRotatesTheFilesAndKeepsTheLedger) {
    std::string state;
    {
        const auto data = open();
        EXPECT_FALSE(data->checkpoint());  // nothing to checkpoint yet
        const Account& cash = data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        const Account& sales = data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        data->post(JournalEntry::create(day(1), "Sale", {JournalEntryLine::debit(cash.id(), usd(5)),
                                                          JournalEntryLine::credit(sales.id(), usd(5))}));
        state = snapshotOf(*data);
        ASSERT_TRUE(data->checkpoint());
        EXPECT_EQ(data->lastCheckpoint(), 3u);
        EXPECT_EQ(filesIn(path_), (std::set<std::string>{"LOCK", snapshotFile(3), logFile(4)}));
        EXPECT_EQ(snapshotOf(*data), state);
        EXPECT_FALSE(data->checkpoint());

        // Changes continue in the new log.
        data->addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset);
        EXPECT_EQ(data->lastChange(), 4u);
        state = snapshotOf(*data);
    }
    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);
    EXPECT_EQ(reopened->replayedChanges(), 1u);
    EXPECT_EQ(reopened->lastCheckpoint(), 3u);
    EXPECT_EQ(reopened->lastChange(), 4u);
}

// A checkpoint writes snapshot-N, then creates wal-(N+1), then removes the
// old files. Each prefix of those steps is a state a crash can leave.
TEST_F(DataDirectoryTest, ACheckpointInterruptedAfterItsSnapshotIsCompletedOnOpen) {
    std::string state;
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        state = snapshotOf(*data);
    }
    {
        // The snapshot step alone, done exactly as checkpoint() does it.
        const ledgercore::persistence::LoadedSession loaded = [&] {
            std::istringstream in(state);
            return ledgercore::persistence::detail::readSnapshot(in);
        }();
        ledgercore::persistence::save(*loaded.chart, *loaded.ledger, *loaded.computedAccounts, path_ / snapshotFile(2));
    }
    writeRawFile(path_ / (snapshotFile(5) + ".tmp"), "an interrupted write");

    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);
    EXPECT_EQ(reopened->replayedChanges(), 0u);
    EXPECT_EQ(reopened->lastCheckpoint(), 2u);
    EXPECT_EQ(filesIn(path_), (std::set<std::string>{"LOCK", snapshotFile(2), logFile(3)}));
    reopened->addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset);
    EXPECT_EQ(reopened->lastChange(), 3u);
}

TEST_F(DataDirectoryTest, ACheckpointInterruptedBeforeRemovingOldFilesIsCompletedOnOpen) {
    std::string state;
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        data->checkpoint();
        data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        state = snapshotOf(*data);
    }
    // Put back what the checkpoint removed: the previous snapshot and log.
    {
        const ledgercore::domain::ChartOfAccounts chart;
        const ledgercore::ledger::Ledger ledger(Currency("USD"));
        const ledgercore::computed::ComputedAccountRegistry computed;
        ledgercore::persistence::save(chart, ledger, computed, path_ / snapshotFile(0));
        ledgercore::persistence::detail::createWal(path_ / logFile(1), 1);
    }
    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);
    EXPECT_EQ(filesIn(path_), (std::set<std::string>{"LOCK", snapshotFile(1), logFile(2)}));
}

// Once snapshot-N exists, the log it supersedes must take no more changes:
// if the next log cannot be created, the directory stops, and reopening
// recovers from the snapshot.
TEST_F(DataDirectoryTest, ACheckpointThatFailsAfterItsSnapshotStopsTheDirectory) {
    std::string state;
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        state = snapshotOf(*data);
        fs::create_directory(path_ / (logFile(3) + ".tmp"));  // where the next log is created
        EXPECT_THROW(data->checkpoint(), PersistenceException);
        EXPECT_TRUE(fs::exists(path_ / snapshotFile(2)));
        EXPECT_TRUE(data->isBroken());
        EXPECT_THROW(data->addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset), PersistenceException);
        EXPECT_EQ(snapshotOf(*data), state);
    }
    fs::remove(path_ / (logFile(3) + ".tmp"));
    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);
    EXPECT_EQ(reopened->lastCheckpoint(), 2u);
    EXPECT_NO_THROW(reopened->addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset));
}

// ---------------------------------------------------------------------
// Inconsistent directories
// ---------------------------------------------------------------------

TEST_F(DataDirectoryTest, MissingChangesAreReportedAsCorruption) {
    { open(); }
    ledgercore::persistence::detail::createWal(path_ / logFile(5), 5);  // changes 1..4 nowhere
    EXPECT_THROW(open(), WalCorruptionException);
}

TEST_F(DataDirectoryTest, ALogWithoutASnapshotIsReportedAsCorruption) {
    { open(); }
    fs::remove(path_ / snapshotFile(0));
    EXPECT_THROW(open(), WalCorruptionException);
    EXPECT_TRUE(fs::exists(path_ / logFile(1)));  // not removed, not replaced
}

TEST_F(DataDirectoryTest, ASnapshotAfterTheLastPossibleChangeIsReportedAsCorruption) {
    fs::create_directory(path_);
    writeRawFile(path_ / snapshotFile(UINT64_MAX), "x");
    EXPECT_THROW(open(), WalCorruptionException);
}

TEST_F(DataDirectoryTest, ALogWhoseNameAndHeaderDisagreeIsReportedAsCorruption) {
    { open(); }
    fs::remove(path_ / logFile(1));
    ledgercore::persistence::detail::createWal(path_ / logFile(1), 9);
    EXPECT_THROW(open(), WalCorruptionException);
}

TEST_F(DataDirectoryTest, ALoggedChangeThatCannotBeReplayedIsReportedAsCorruption) {
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    }
    {
        // Well framed and checksummed, but not a change this ledger accepts.
        auto recovered = ledgercore::persistence::detail::openWal(path_ / logFile(1));
        recovered.log->append("ACCOUNT ROOT 1000 Asset \"Duplicate\"\n");
    }
    const auto logSize = fs::file_size(path_ / logFile(1));
    try {
        open();
        FAIL() << "expected WalCorruptionException";
    } catch (const WalCorruptionException& e) {
        EXPECT_NE(std::string(e.what()).find("change 2"), std::string::npos) << e.what();
    }
    EXPECT_EQ(fs::file_size(path_ / logFile(1)), logSize);
}

// ---------------------------------------------------------------------
// Failures
// ---------------------------------------------------------------------

TEST_F(DataDirectoryTest, ATornFinalRecordIsRemoved) {
    std::string state;
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        state = snapshotOf(*data);
    }
    const std::string record =
        ledgercore::persistence::detail::encodeWalRecord(2, "ACCOUNT ROOT 4000 Revenue \"Sales\"\n");
    {
        std::ofstream out(path_ / logFile(1), std::ios::binary | std::ios::app);
        out << record.substr(0, record.size() - 3);  // a change whose call never returned
    }
    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);
    EXPECT_EQ(reopened->discardedTailBytes(), record.size() - 3);
    EXPECT_EQ(reopened->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue).code().value(), "4000");
    EXPECT_EQ(reopened->lastChange(), 2u);
}

#ifndef _WIN32
// Restores a resource limit and a signal disposition on scope exit.
class ScopedFileSizeLimit {
public:
    explicit ScopedFileSizeLimit(rlim_t limit) {
        ::getrlimit(RLIMIT_FSIZE, &original_);
        previousHandler_ = std::signal(SIGXFSZ, SIG_IGN);  // fail the write with EFBIG instead
        rlimit lowered = original_;
        lowered.rlim_cur = limit;
        ::setrlimit(RLIMIT_FSIZE, &lowered);
    }
    ~ScopedFileSizeLimit() {
        ::setrlimit(RLIMIT_FSIZE, &original_);
        std::signal(SIGXFSZ, previousHandler_);
    }
    ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
    ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;

private:
    rlimit original_{};
    void (*previousHandler_)(int) = nullptr;
};

TEST_F(DataDirectoryTest, AFailedLogWriteRefusesChangesUntilReopened) {
    std::string state;
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        state = snapshotOf(*data);
        const auto logSize = static_cast<rlim_t>(fs::file_size(path_ / logFile(1)));
        {
            const ScopedFileSizeLimit limit(logSize + 10);  // fails partway through the next record
            EXPECT_THROW(data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue), PersistenceException);
        }
        EXPECT_TRUE(data->isBroken());
        EXPECT_EQ(snapshotOf(*data), state);  // the change was not made
        EXPECT_THROW(data->addRootAccount(AccountCode("4100"), "Other", AccountType::Revenue), PersistenceException);
        EXPECT_THROW(data->checkpoint(), PersistenceException);
        EXPECT_EQ(snapshotOf(*data), state);
    }
    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);
    EXPECT_FALSE(reopened->isBroken());
    EXPECT_NO_THROW(reopened->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue));
}

// A checkpoint whose snapshot cannot be written leaves no snapshot behind,
// so the log stays current and the directory carries on.
TEST_F(DataDirectoryTest, ACheckpointWhoseSnapshotCannotBeWrittenLeavesTheDirectoryUsable) {
    std::string state;
    {
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        {
            const ScopedFileSizeLimit limit(10);  // the snapshot fails within its header
            EXPECT_THROW(data->checkpoint(), PersistenceException);
        }
        EXPECT_FALSE(data->isBroken());
        EXPECT_EQ(filesIn(path_), (std::set<std::string>{"LOCK", snapshotFile(0), logFile(1)}));
        data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        EXPECT_TRUE(data->checkpoint());
        state = snapshotOf(*data);
    }
    EXPECT_EQ(snapshotOf(*open()), state);
}
#endif

// ---------------------------------------------------------------------
// Idempotent requests and reversals
// ---------------------------------------------------------------------

class DataDirectoryRequestTest : public DataDirectoryTest {
protected:
    void SetUp() override {
        DataDirectoryTest::SetUp();
        const auto data = open();
        data->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        data->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
    }

    static JournalEntry sale(const DataDirectory& data, std::int64_t cents) {
        return JournalEntry::create(day(1), "Sale",
                                    {JournalEntryLine::debit(data.chart().findByCode(AccountCode("1000"))->id(), usd(cents)),
                                     JournalEntryLine::credit(data.chart().findByCode(AccountCode("4000"))->id(), usd(cents))});
    }

    static ledgercore::ledger::PostingMetadata keyed(const std::string& key) {
        ledgercore::ledger::PostingMetadata metadata;
        metadata.idempotencyKey = ledgercore::ledger::IdempotencyKey(key);
        return metadata;
    }
};

// A clock a test can set -- including backwards.
class SteppedClock {
public:
    explicit SteppedClock(std::chrono::system_clock::time_point start) : now_(std::make_shared<Time>(start)) {}
    DataDirectory::Clock clock() const {
        const std::shared_ptr<Time> now = now_;
        return [now] { return *now; };
    }
    void set(std::chrono::system_clock::time_point t) { *now_ = t; }

private:
    using Time = std::chrono::system_clock::time_point;
    std::shared_ptr<Time> now_;
};

std::chrono::system_clock::time_point micros(std::int64_t n) {
    return std::chrono::system_clock::time_point{} +
           std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::microseconds(n));
}

constexpr std::int64_t kNowMicros = 1781000000000000;  // 2026-06-09

// Each posting is recorded at the directory's clock, read once before the
// record is logged; the log, a checkpoint, and a reopen all reproduce it
// exactly, and the clock stepping back cannot make times go backwards.
TEST_F(DataDirectoryRequestTest, EveryPostingIsRecordedAtTheClocksTimeDurably) {
    SteppedClock clock(micros(kNowMicros));
    std::vector<std::optional<std::chrono::system_clock::time_point>> recorded;
    {
        const auto data = DataDirectory::open(path_, Currency("USD"), clock.clock());
        data->post(sale(*data, 100));
        clock.set(micros(kNowMicros + 10));
        data->submit(sale(*data, 200), keyed("order-1"));
        clock.set(micros(kNowMicros - 3600'000'000LL));  // an hour back: an NTP step
        data->post(sale(*data, 300));
        for (const auto& posted : data->ledger().postedEntries()) {
            recorded.push_back(posted.recordedAt());
        }
    }
    const std::vector<std::optional<std::chrono::system_clock::time_point>> expected{
        micros(kNowMicros), micros(kNowMicros + 10), micros(kNowMicros + 11)};
    EXPECT_EQ(recorded, expected);

    for (int reopen = 0; reopen < 2; ++reopen) {
        const auto data = open();  // first from the log, then from the checkpoint
        std::vector<std::optional<std::chrono::system_clock::time_point>> reloaded;
        for (const auto& posted : data->ledger().postedEntries()) {
            reloaded.push_back(posted.recordedAt());
        }
        EXPECT_EQ(reloaded, expected) << "reopen " << reopen;
        EXPECT_EQ(data->ledger().latestRecordedAt(), micros(kNowMicros + 11));
        if (reopen == 0) {
            ASSERT_TRUE(data->checkpoint());
        }
    }
}

// A retry is answered with the original posting, original time included,
// however much later it comes.
TEST_F(DataDirectoryRequestTest, ARetryKeepsTheOriginalRecordedTime) {
    SteppedClock clock(micros(kNowMicros));
    const auto data = DataDirectory::open(path_, Currency("USD"), clock.clock());
    const auto first = data->submit(sale(*data, 500), keyed("order-1"));
    clock.set(micros(kNowMicros + 86'400'000'000LL));
    const auto retry = data->submit(sale(*data, 500), keyed("order-1"));
    EXPECT_TRUE(retry.replayed);
    EXPECT_EQ(data->ledger().findPosting(first.id)->recordedAt(), micros(kNowMicros));
}

// When the directory recorded a change is the directory's to say.
TEST_F(DataDirectoryRequestTest, ACallerCannotChooseTheRecordedTime) {
    const auto data = open();
    const std::uint64_t before = data->lastChange();
    ledgercore::ledger::PostingMetadata backdated = keyed("order-1");
    backdated.recordedAt = micros(kNowMicros);
    EXPECT_THROW(data->submit(sale(*data, 500), backdated), std::invalid_argument);
    EXPECT_EQ(data->lastChange(), before);
    EXPECT_TRUE(data->ledger().postedEntries().empty());
    EXPECT_FALSE(data->submit(sale(*data, 500), keyed("order-1")).replayed);  // the key was not used up
}

TEST_F(DataDirectoryRequestTest, ARetryIsAnsweredWithoutBeingLogged) {
    const auto data = open();
    const auto first = data->submit(sale(*data, 500), keyed("order-1"));
    ASSERT_FALSE(first.replayed);
    const std::uint64_t logged = data->lastChange();
    const auto logSize = fs::file_size(path_ / logFile(1));

    const auto again = data->submit(sale(*data, 500), keyed("order-1"));
    EXPECT_TRUE(again.replayed);
    EXPECT_EQ(again.id, first.id);
    EXPECT_EQ(data->lastChange(), logged);
    EXPECT_EQ(fs::file_size(path_ / logFile(1)), logSize);
    // A different request under the key is refused, and not logged either.
    EXPECT_THROW(data->submit(sale(*data, 501), keyed("order-1")), ledgercore::posting::IdempotencyKeyReusedException);
    EXPECT_EQ(data->lastChange(), logged);
}

TEST_F(DataDirectoryRequestTest, ARequestWhoseReplyWasLostIsReplayedAfterReopening) {
    // The process stops after logging the posting, before its caller hears
    // of it: the caller's retry, against the recovered ledger, must find
    // the posting rather than make a second one.
    ledgercore::ledger::PostingId id{0};
    {
        const auto data = open();
        id = data->submit(sale(*data, 500), keyed("order-1")).id;
    }
    for (int reopen = 0; reopen < 2; ++reopen) {
        const auto data = open();
        const auto retry = data->submit(sale(*data, 500), keyed("order-1"));
        EXPECT_TRUE(retry.replayed);
        EXPECT_EQ(retry.id, id);
        EXPECT_EQ(data->ledger().postedEntries().size(), 1u);
        if (reopen == 0) {
            ASSERT_TRUE(data->checkpoint());  // the second reopen reads the key from the snapshot
        }
    }
}

TEST_F(DataDirectoryRequestTest, ReversalsAndKeysSurviveTheLogAndACheckpoint) {
    std::string expected;
    {
        const auto data = open();
        const auto original = data->post(sale(*data, 500));
        ledgercore::ledger::PostingMetadata reversal = keyed("refund-1");
        reversal.reverses = original;
        data->submit(ledgercore::posting::reversalOf(data->ledger(), original, day(2), "Refund"), reversal);
        expected = snapshotOf(*data);
        // Every posting is recorded with its time (AT), so the snapshot
        // comparisons below check that times survive the log and a
        // checkpoint exactly too.
        EXPECT_NE(expected.find("\"Refund\" KEY refund-1 REVERSES 1 AT "), std::string::npos) << expected;
    }
    {
        const auto data = open();  // from the log
        EXPECT_EQ(snapshotOf(*data), expected);
        EXPECT_EQ(data->ledger().reversalOf(ledgercore::ledger::PostingId(1)), ledgercore::ledger::PostingId(2));
        ASSERT_TRUE(data->checkpoint());
    }
    const auto data = open();  // from the snapshot
    EXPECT_EQ(snapshotOf(*data), expected);
    ledgercore::ledger::PostingMetadata twice;
    twice.reverses = ledgercore::ledger::PostingId(1);
    EXPECT_THROW(data->submit(ledgercore::posting::reversalOf(data->ledger(), ledgercore::ledger::PostingId(1), day(3),
                                                              "Twice"),
                              twice),
                 ledgercore::posting::PostingAlreadyReversedException);
}

} // namespace


// ---------------------------------------------------------------------
// Group commit: concurrent changes
// ---------------------------------------------------------------------

// One caller at a time: no change can share a sync, so each is written and
// synced before it returns -- five changes, five syncs. (CI runs this under
// strace and requires each write to the log to be followed by an fsync of
// the log before the next write: no test can see a missing sync, since a
// killed process does not lose the page cache.)
TEST_F(DataDirectoryRequestTest, EachChangeIsSyncedBeforeItReturns) {
    const auto data = open();
    const std::uint64_t syncsBefore = data->syncCount();
    data->addRootAccount(AccountCode("5000"), "Expenses", AccountType::Expense);
    data->submit(sale(*data, 100), keyed("order-1"));
    data->post(sale(*data, 200));
    data->defineAccountingPeriod(Period(day(1), day(32)));
    data->submit(sale(*data, 300), keyed("order-2"));
    EXPECT_EQ(data->syncCount() - syncsBefore, 5u);
    EXPECT_EQ(data->lastChange(), 2u + 5u);
}

class DataDirectoryConcurrencyTest : public DataDirectoryRequestTest {
protected:
    // Runs body(thread) on `threads` threads released together.
    template <typename Body>
    static void runTogether(int threads, Body body) {
        std::atomic<int> ready{0};
        std::vector<std::thread> running;
        running.reserve(static_cast<std::size_t>(threads));
        for (int t = 0; t < threads; ++t) {
            running.emplace_back([&, t] {
                ready.fetch_add(1);
                while (ready.load() < threads) {
                    std::this_thread::yield();
                }
                body(t);
            });
        }
        for (std::thread& thread : running) {
            thread.join();
        }
    }
};

// Many writers at once: every posting is made exactly once, durably, and
// they share syncs -- fewer syncs than postings.
TEST_F(DataDirectoryConcurrencyTest, ConcurrentPostingsShareSyncsAndAllSurviveReopening) {
    constexpr int kThreads = 16;
    constexpr int kEach = 25;
    std::map<std::string, ledgercore::ledger::PostingId> ids;
    std::mutex idsMutex;
    std::string state;
    std::uint64_t syncs = 0;
    {
        const auto data = open();
        const std::uint64_t before = data->lastChange();
        runTogether(kThreads, [&](int t) {
            for (int i = 0; i < kEach; ++i) {
                const std::string key = "t" + std::to_string(t) + "-" + std::to_string(i);
                const auto outcome = data->submit(sale(*data, 100 + i), keyed(key));
                EXPECT_FALSE(outcome.replayed) << key;
                const std::lock_guard<std::mutex> guard(idsMutex);
                ids.emplace(key, outcome.id);
            }
        });
        ASSERT_EQ(ids.size(), static_cast<std::size_t>(kThreads * kEach));
        EXPECT_EQ(data->lastChange(), before + kThreads * kEach);
        EXPECT_EQ(data->ledger().postedEntries().size(), static_cast<std::size_t>(kThreads * kEach));
        std::set<std::uint64_t> distinct;
        for (const auto& [key, id] : ids) {
            distinct.insert(id.value());
        }
        EXPECT_EQ(distinct.size(), ids.size());
        syncs = data->syncCount();
        EXPECT_GE(syncs, 1u);
        EXPECT_LT(syncs, static_cast<std::uint64_t>(kThreads * kEach)) << "no two postings shared a sync";
        state = snapshotOf(*data);
    }
    std::cout << "[ INFO     ] " << kThreads * kEach << " postings in " << syncs << " syncs\n";
    const auto reopened = open();
    EXPECT_EQ(snapshotOf(*reopened), state);  // what was served is what was durable
    for (const auto& [key, id] : ids) {
        const auto* found = reopened->ledger().findByIdempotencyKey(ledgercore::ledger::IdempotencyKey(key));
        ASSERT_NE(found, nullptr) << key;
        EXPECT_EQ(found->id(), id) << key;
    }
}

// The same request sent by many clients at once -- retries racing each
// other, possibly in the same batch -- is posted once; everyone gets its id.
TEST_F(DataDirectoryConcurrencyTest, ConcurrentRetriesOfOneKeyPostItExactlyOnce) {
    constexpr int kThreads = 16;
    const auto data = open();
    std::vector<std::optional<ledgercore::posting::PostingOutcome>> outcomes(kThreads);
    std::atomic<int> answeredTooSoon{0};
    runTogether(kThreads, [&](int t) {
        const auto outcome = data->submit(sale(*data, 500), keyed("order-1"));
        outcomes[static_cast<std::size_t>(t)] = outcome;
        // Answered -- replay or not -- only once the posting it names is
        // durable, so it is already in the ledger readers see.
        const auto readLock = data->lockForReading();
        if (data->ledger().findPosting(outcome.id) == nullptr) {
            ++answeredTooSoon;
        }
    });
    EXPECT_EQ(answeredTooSoon.load(), 0);
    int made = 0;
    for (const auto& outcome : outcomes) {
        ASSERT_TRUE(outcome.has_value());
        made += outcome->replayed ? 0 : 1;
        EXPECT_EQ(outcome->id, outcomes[0]->id);
    }
    EXPECT_EQ(made, 1);
    EXPECT_EQ(data->ledger().postedEntries().size(), 1u);
}

// Writers take turns in arrival order: under sustained contention every
// one of them makes progress. (A plain mutex let one thread take it back
// again and again while others completed nothing for seconds.)
TEST_F(DataDirectoryConcurrencyTest, EveryConcurrentWriterGetsItsTurn) {
    constexpr int kThreads = 8;
    constexpr int kTotal = 400;
    const auto data = open();
    std::atomic<int> started{0};
    std::vector<int> completed(kThreads, 0);
    runTogether(kThreads, [&](int t) {
        for (int i = 0; started.fetch_add(1) < kTotal; ++i) {
            data->submit(sale(*data, 100), keyed("t" + std::to_string(t) + "-" + std::to_string(i)));
            ++completed[static_cast<std::size_t>(t)];
        }
    });
    const int fewest = *std::min_element(completed.begin(), completed.end());
    const int most = *std::max_element(completed.begin(), completed.end());
    std::cout << "[ INFO     ] postings per writer: fewest " << fewest << ", most " << most << "\n";
    // A fair share is 50 each; a quarter of it is a wide margin for
    // scheduling noise, and far from starvation.
    EXPECT_GE(fewest, kTotal / kThreads / 4);
}

// A request built during its turn sees every change before it, durable or
// not. Each builder records how many postings it saw; a posting's id is its
// position, so it must have seen exactly id - 1 of them -- including those
// other threads made moments earlier, still waiting for their sync. Each
// thread then reverses its posting, built the same way.
TEST_F(DataDirectoryConcurrencyTest, RequestsAreBuiltAgainstChangesNotYetDurable) {
    constexpr int kThreads = 8;
    constexpr int kEach = 15;
    std::string state;
    std::atomic<int> mismatches{0};
    {
        const auto data = open();
        runTogether(kThreads, [&](int t) {
            for (int i = 0; i < kEach; ++i) {
                const std::string key = "t" + std::to_string(t) + "-" + std::to_string(i);
                std::size_t seen = 0;
                const auto original = data->submit(
                    [&](const ledgercore::domain::ChartOfAccounts& chart, const ledgercore::ledger::Ledger& ledger) {
                        seen = ledger.postedEntries().size();
                        const Money amount = usd(100 + i);
                        return DataDirectory::PostingRequest{
                            JournalEntry::create(day(1), "Sale " + key,
                                                 {JournalEntryLine::debit(chart.findByCode(AccountCode("1000"))->id(), amount),
                                                  JournalEntryLine::credit(chart.findByCode(AccountCode("4000"))->id(), amount)}),
                            keyed(key)};
                    });
                if (original.id.value() != seen + 1) {
                    ++mismatches;
                }
                const auto reversal = data->submit(
                    [&](const ledgercore::domain::ChartOfAccounts&, const ledgercore::ledger::Ledger& ledger) {
                        ledgercore::ledger::PostingMetadata metadata = keyed("undo-" + key);
                        metadata.reverses = original.id;
                        return DataDirectory::PostingRequest{
                            ledgercore::posting::reversalOf(ledger, original.id, day(2), "Undo " + key), metadata};
                    });
                EXPECT_FALSE(reversal.replayed);
                const auto readLock = data->lockForReading();  // other threads' changes are being made
                EXPECT_EQ(data->ledger().reversalOf(original.id), reversal.id) << key;
            }
        });
        EXPECT_EQ(mismatches.load(), 0) << "a request was built without seeing every posting before it";
        EXPECT_EQ(data->ledger().postedEntries().size(), static_cast<std::size_t>(2 * kThreads * kEach));
        state = snapshotOf(*data);
    }
    EXPECT_EQ(snapshotOf(*open()), state);
}

// A sync fails while many writers wait on it: every one of them fails (its
// outcome unknown), no waiting writer leads a retry of the sync -- after a
// failed fsync the kernel may have dropped the data, so a retry could
// "succeed" without it -- and reopening recovers every change acknowledged
// before, and nothing that was never sent.
TEST_F(DataDirectoryConcurrencyTest, ASyncFailureFailsEveryWaitingWriterAndIsNeverRetried) {
    using ledgercore::persistence::detail::SyncFailureForTesting;
    constexpr int kThreads = 8;
    constexpr int kEach = 5;
    std::set<std::string> acknowledged;
    std::set<std::string> sent;
    std::mutex keysMutex;
    std::atomic<int> failures{0};
    {
        const auto data = open();
        for (int i = 0; i < 3; ++i) {
            const std::string key = "before-" + std::to_string(i);
            sent.insert(key);
            data->submit(sale(*data, 100), keyed(key));
            acknowledged.insert(key);
        }

        const std::uint64_t syncsBefore = SyncFailureForTesting::syncCalls();
        {
            const SyncFailureForTesting failure(1, ledgercore::testsupport::kIoErrorCode);
            runTogether(kThreads, [&](int t) {
                for (int i = 0; i < kEach; ++i) {
                    const std::string key = "t" + std::to_string(t) + "-" + std::to_string(i);
                    {
                        const std::lock_guard<std::mutex> guard(keysMutex);
                        sent.insert(key);
                    }
                    try {
                        data->submit(sale(*data, 100), keyed(key));
                        const std::lock_guard<std::mutex> guard(keysMutex);
                        acknowledged.insert(key);
                    } catch (const PersistenceException&) {
                        failures.fetch_add(1);
                    }
                }
            });
        }
        EXPECT_EQ(SyncFailureForTesting::syncCalls(), syncsBefore + 1);  // the failed sync, never retried
        EXPECT_EQ(failures.load(), kThreads * kEach);                       // nothing after it succeeded
        EXPECT_TRUE(data->isBroken());
        EXPECT_EQ(data->lastChange(), 5u);  // two accounts, then the three acknowledged postings
    }

    const auto reopened = open();
    std::set<std::string> recovered;
    for (const auto& posted : reopened->ledger().postedEntries()) {
        recovered.insert(posted.idempotencyKey()->value());
    }
    for (const std::string& key : acknowledged) {
        EXPECT_EQ(recovered.count(key), 1u) << "acknowledged but lost: " << key;
    }
    for (const std::string& key : recovered) {
        EXPECT_EQ(sent.count(key), 1u) << "recovered but never sent: " << key;
    }
    EXPECT_FALSE(reopened->isBroken());
    EXPECT_NO_THROW(reopened->submit(sale(*reopened, 100), keyed("after-reopening")));
}

#ifndef _WIN32
// The log fails while many changes are in flight: every change not yet
// durable fails (its outcome unknown), the directory stops, and reopening
// recovers every change that was acknowledged -- and nothing that was
// never sent.
TEST_F(DataDirectoryConcurrencyTest, ALogFailureDuringConcurrentWritesLosesNothingAcknowledged) {
    constexpr int kThreads = 8;
    std::set<std::string> acknowledged;
    std::set<std::string> sent;
    std::mutex keysMutex;
    {
        const auto data = open();
        const auto logSize = static_cast<rlim_t>(fs::file_size(path_ / logFile(1)));
        const ScopedFileSizeLimit limit(logSize + 6000);  // room for some dozens of postings, then EFBIG
        runTogether(kThreads, [&](int t) {
            for (int i = 0;; ++i) {
                const std::string key = "t" + std::to_string(t) + "-" + std::to_string(i);
                {
                    const std::lock_guard<std::mutex> guard(keysMutex);
                    sent.insert(key);
                }
                try {
                    data->submit(sale(*data, 100), keyed(key));
                } catch (const PersistenceException&) {
                    return;  // unknown outcome; the directory is broken from here on
                }
                const std::lock_guard<std::mutex> guard(keysMutex);
                acknowledged.insert(key);
            }
        });
        EXPECT_TRUE(data->isBroken());
    }
    ASSERT_FALSE(acknowledged.empty());
    const auto reopened = open();
    std::set<std::string> recovered;
    for (const auto& posted : reopened->ledger().postedEntries()) {
        recovered.insert(posted.idempotencyKey()->value());
    }
    for (const std::string& key : acknowledged) {
        EXPECT_EQ(recovered.count(key), 1u) << "acknowledged but lost: " << key;
    }
    for (const std::string& key : recovered) {
        EXPECT_EQ(sent.count(key), 1u) << "recovered but never sent: " << key;
    }
    std::cout << "[ INFO     ] " << acknowledged.size() << " acknowledged, " << recovered.size() << " recovered\n";
}
#endif

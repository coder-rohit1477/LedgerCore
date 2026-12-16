// service::LedgerService: a data directory shared by many threads. What
// these tests pin down:
//   - every change works through the service and is durable;
//   - under concurrent writers, readers, and checkpoints, every read sees
//     one consistent point in the ledger's history (balances always equal
//     the entries visible with them; nothing goes backwards), and a key
//     raced by several writers is posted exactly once;
//   - after a log failure the service stops serving (crash-only), and
//     reopening the directory recovers.
// The concurrency tests are run under ThreadSanitizer in CI.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/posting/PostingExceptions.h"
#include "ledgercore/service/LedgerService.h"

#include "TestPlatform.h"

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

namespace {

namespace fs = std::filesystem;
using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountId;
using ledgercore::domain::AccountType;
using ledgercore::domain::Currency;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::domain::Period;
using ledgercore::ledger::IdempotencyKey;
using ledgercore::ledger::PostingId;
using ledgercore::ledger::PostingMetadata;
using ledgercore::persistence::DataDirectory;
using ledgercore::service::LedgerService;
using ledgercore::service::ServiceUnavailableException;

constexpr std::int64_t kJan1st2026 = 1767225600;
constexpr std::int64_t kDay = 86400;

std::chrono::system_clock::time_point day(std::int64_t n) {
    return std::chrono::system_clock::time_point{} + std::chrono::seconds(kJan1st2026 + n * kDay);
}

Money usd(std::int64_t cents) {
    return Money::ofMinorUnits(cents, Currency("USD"));
}

PostingMetadata keyed(const std::string& key) {
    PostingMetadata metadata;
    metadata.idempotencyKey = IdempotencyKey(key);
    return metadata;
}

class LedgerServiceTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_service");
        service_ = std::make_unique<LedgerService>(DataDirectory::open(root_ / "ledger", Currency("USD")));
        cash_ = service_->addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        sales_ = service_->addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
    }

    void TearDown() override {
        service_.reset();
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    JournalEntry sale(std::int64_t dayNumber, const std::string& description, std::int64_t cents) const {
        return JournalEntry::create(day(dayNumber), description,
                                    {JournalEntryLine::debit(cash_, usd(cents)), JournalEntryLine::credit(sales_, usd(cents))});
    }

    std::unique_ptr<DataDirectory> reopen() {
        service_.reset();
        return DataDirectory::open(root_ / "ledger", Currency("USD"));
    }

    fs::path root_;
    std::unique_ptr<LedgerService> service_;
    AccountId cash_{0};
    AccountId sales_{0};
};

// ---------------------------------------------------------------------
// Each change, through the service
// ---------------------------------------------------------------------

TEST_F(LedgerServiceTest, EveryKindOfChangeIsMadeAndDurable) {
    service_->addRootAccount(AccountCode("3100"), "Retained", AccountType::Equity);
    service_->addChildAccount(AccountCode("1000"), AccountCode("1010"), "Till");
    // 1000 is a group now; post to its child.
    const AccountId till = service_->read([](const LedgerService::View& view) {
        return view.chart.findByCode(AccountCode("1010"))->id();
    });
    const Period january(day(0), day(31));
    service_->defineAccountingPeriod(january);
    const auto sold = service_->submit(
        JournalEntry::create(day(4), "Sale", {JournalEntryLine::debit(till, usd(500)), JournalEntryLine::credit(sales_, usd(500))}),
        keyed("order-1"));
    EXPECT_FALSE(sold.replayed);
    const auto refunded = service_->reverse(sold.id, day(5), "Refund", IdempotencyKey("refund-1"));
    EXPECT_FALSE(refunded.replayed);
    EXPECT_TRUE(service_->reverse(sold.id, day(5), "Refund", IdempotencyKey("refund-1")).replayed);
    service_->submit(JournalEntry::create(day(6), "Sale", {JournalEntryLine::debit(till, usd(70)), JournalEntryLine::credit(sales_, usd(70))}),
                     PostingMetadata{});
    const PostingId closing = service_->close(AccountCode("3100"), day(31));
    service_->closeAccountingPeriod(january);
    service_->defineComputedAccount(ledgercore::formula::ComputedAccountName("Doubled"), "#4000 * 2");

    const auto status = service_->status();
    EXPECT_TRUE(status.serving);
    EXPECT_EQ(status.lastChange, 11u);

    const auto reopened = reopen();
    EXPECT_EQ(reopened->ledger().postedEntries().size(), 4u);
    EXPECT_TRUE(reopened->ledger().findPosting(closing)->entry().isClosing());
    EXPECT_EQ(reopened->ledger().reversalOf(sold.id), refunded.id);
    EXPECT_EQ(reopened->computedAccounts().definitions().size(), 1u);
}

TEST_F(LedgerServiceTest, ARejectedChangeThrowsItsOwnExceptionAndTheServiceCarriesOn) {
    EXPECT_THROW(service_->addChildAccount(AccountCode("9999"), AccountCode("9100"), "Orphan"),
                 ledgercore::posting::AccountNotFoundException);
    EXPECT_THROW(service_->close(AccountCode("9999"), day(31)), ledgercore::posting::AccountNotFoundException);
    EXPECT_THROW(service_->reverse(PostingId(7), day(1), "Nothing", std::nullopt),
                 ledgercore::posting::UnknownPostingException);
    service_->submit(sale(1, "Sale", 5), keyed("order-1"));
    EXPECT_THROW(service_->submit(sale(1, "Sale", 6), keyed("order-1")),
                 ledgercore::posting::IdempotencyKeyReusedException);
    EXPECT_TRUE(service_->serving());
    EXPECT_EQ(service_->status().lastChange, 3u);
}

TEST_F(LedgerServiceTest, AReadReturnsAValueComputedUnderOneLock) {
    service_->submit(sale(1, "Sale", 5), PostingMetadata{});
    const auto [entries, balance] = service_->read([&](const LedgerService::View& view) {
        return std::make_pair(view.ledger.postedEntries().size(), view.ledger.balance(cash_));
    });
    EXPECT_EQ(entries, 1u);
    EXPECT_EQ(balance, usd(5));
}

TEST(LedgerServiceConstructionTest, NeedsADataDirectory) {
    EXPECT_THROW(LedgerService(nullptr), std::invalid_argument);
}

// ---------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------

TEST_F(LedgerServiceTest, ConcurrentWritersReadersAndCheckpointsSeeOneConsistentHistory) {
    constexpr int kKeys = 60;
    constexpr int kWriters = 4;
    constexpr int kReaders = 3;

    // Every writer posts every key's entry, in its own order: each key is
    // raced by all writers, and exactly one may post it.
    std::mutex outcomesMutex;
    std::map<int, std::vector<ledgercore::posting::PostingOutcome>> outcomes;  // key -> one per writer
    std::atomic<int> writersDone{0};
    std::atomic<int> readsChecked{0};
    std::atomic<bool> readerFailed{false};

    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
            std::vector<int> order(kKeys);
            for (int k = 0; k < kKeys; ++k) {
                order[static_cast<std::size_t>(k)] = k;
            }
            std::shuffle(order.begin(), order.end(), std::mt19937(static_cast<unsigned>(1000 + w)));
            for (const int k : order) {
                const auto outcome = service_->submit(sale(1 + k % 20, "entry-" + std::to_string(k), 1 + k),
                                                      keyed("key-" + std::to_string(k)));
                const std::lock_guard<std::mutex> lock(outcomesMutex);
                outcomes[k].push_back(outcome);
            }
            writersDone.fetch_add(1);
        });
    }
    for (int r = 0; r < kReaders; ++r) {
        threads.emplace_back([&] {
            std::size_t lastSeen = 0;
            while (writersDone.load() < kWriters) {
                // Everything visible in one read must agree with itself.
                const bool consistent = service_->read([&](const LedgerService::View& view) {
                    std::int64_t total = 0;
                    std::set<std::string> keys;
                    for (const auto& posted : view.ledger.postedEntries()) {
                        total += posted.entry().lines().front().amount().minorUnits();
                        keys.insert(posted.idempotencyKey()->value());
                    }
                    const std::size_t seen = view.ledger.postedEntries().size();
                    const bool ok = view.ledger.balance(cash_) == usd(total) && view.ledger.balance(sales_) == usd(total)
                                    && keys.size() == seen && seen >= lastSeen;
                    lastSeen = seen;
                    return ok;
                });
                if (!consistent) {
                    readerFailed.store(true);
                }
                readsChecked.fetch_add(1);
            }
        });
    }
    threads.emplace_back([&] {
        while (writersDone.load() < kWriters) {
            service_->checkpoint();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    for (std::thread& thread : threads) {
        thread.join();
    }

    EXPECT_FALSE(readerFailed.load()) << "a read saw an inconsistent ledger";
    EXPECT_GT(readsChecked.load(), 0);
    ASSERT_EQ(outcomes.size(), static_cast<std::size_t>(kKeys));
    for (const auto& [key, attempts] : outcomes) {
        ASSERT_EQ(attempts.size(), static_cast<std::size_t>(kWriters));
        EXPECT_EQ(std::count_if(attempts.begin(), attempts.end(), [](const auto& o) { return !o.replayed; }), 1)
            << "key-" << key << " was not posted exactly once";
        for (const auto& attempt : attempts) {
            EXPECT_EQ(attempt.id, attempts.front().id) << "key-" << key;
        }
    }
    const std::int64_t expectedTotal = kKeys * (kKeys + 1) / 2;
    EXPECT_EQ(service_->read([&](const LedgerService::View& view) { return view.ledger.balance(cash_); }),
              usd(expectedTotal));

    // And all of it is durable, whichever checkpoint and log it ended up in.
    const auto reopened = reopen();
    EXPECT_EQ(reopened->ledger().postedEntries().size(), static_cast<std::size_t>(kKeys));
    EXPECT_EQ(reopened->ledger().balance(cash_), usd(expectedTotal));
}

// ---------------------------------------------------------------------
// Failure: crash-only
// ---------------------------------------------------------------------

#ifndef _WIN32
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

TEST_F(LedgerServiceTest, AfterALogFailureTheServiceStopsServingUntilRestarted) {
    service_->submit(sale(1, "Before", 5), PostingMetadata{});
    const auto logSize = static_cast<rlim_t>(fs::file_size(root_ / "ledger" / "wal-00000000000000000001"));
    {
        const ScopedFileSizeLimit limit(logSize + 10);  // fails partway through the next record
        EXPECT_THROW(service_->submit(sale(2, "Lost", 6), PostingMetadata{}),
                     ledgercore::persistence::PersistenceException);
    }
    EXPECT_FALSE(service_->serving());
    EXPECT_FALSE(service_->status().serving);
    EXPECT_THROW(service_->submit(sale(3, "After", 7), PostingMetadata{}), ServiceUnavailableException);
    EXPECT_THROW(service_->read([](const LedgerService::View& view) { return view.ledger.postedEntries().size(); }),
                 ServiceUnavailableException);
    EXPECT_THROW(service_->checkpoint(), ServiceUnavailableException);

    // A restart recovers what the log durably holds, and serves again.
    service_.reset();
    LedgerService restarted(DataDirectory::open(root_ / "ledger", Currency("USD")));
    EXPECT_TRUE(restarted.serving());
    EXPECT_EQ(restarted.read([](const LedgerService::View& view) { return view.ledger.postedEntries().size(); }), 1u);
    EXPECT_FALSE(restarted.submit(sale(3, "After", 7), PostingMetadata{}).replayed);
}
#endif

} // namespace

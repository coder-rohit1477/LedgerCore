// Allocation-failure (fault-injection) tests: each mutating operation is run
// with the global operator new armed to throw std::bad_alloc at its 0th,
// 1st, 2nd, ... allocation until the operation completes. After every
// injected failure no observable state may have changed (strong
// guarantee); after the final, successful attempt the operation's effect
// must be fully visible.

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <new>
#include <string>
#include <vector>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/posting/PostingEngine.h"

namespace {

// -1: disarmed. Otherwise the number of allocations still allowed before
// the next one throws.
long g_allocationsUntilFailure = -1;

// MSVC's debug standard library (_ITERATOR_DEBUG_LEVEL == 2, the default
// in Debug builds) allocates a container proxy inside container
// operations that are noexcept -- including move construction -- and
// terminates by design if that allocation fails. Failing it would test the
// standard library's debug bookkeeping, not LedgerCore, so allocations of
// exactly the proxy's size are never failed (nor counted) there; every
// other allocation is still failed in turn. No other configuration or
// platform exempts anything.
void* allocate(std::size_t size) {
#if defined(_MSC_VER) && defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL == 2
    if (size == sizeof(std::_Container_proxy)) {
        if (void* memory = std::malloc(size)) {
            return memory;
        }
        throw std::bad_alloc();
    }
#endif
    if (g_allocationsUntilFailure == 0) {
        g_allocationsUntilFailure = -1;
        throw std::bad_alloc();
    }
    if (g_allocationsUntilFailure > 0) {
        --g_allocationsUntilFailure;
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size)) {
        return memory;
    }
    throw std::bad_alloc();
}

} // namespace

// Every allocation and deallocation form goes through malloc/free, so a
// sanitizer runtime never sees memory allocated by one family and freed by
// another (the standard library uses the nothrow forms internally).
void* operator new(std::size_t size) {
    return allocate(size);
}
void* operator new[](std::size_t size) {
    return allocate(size);
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return allocate(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return allocate(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void operator delete(void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}
void operator delete(void* memory) noexcept {
    std::free(memory);
}
void operator delete[](void* memory) noexcept {
    std::free(memory);
}
void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

using ledgercore::computed::ComputedAccountRegistry;
using ledgercore::domain::Account;
using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountId;
using ledgercore::domain::AccountType;
using ledgercore::domain::ChartOfAccounts;
using ledgercore::domain::Currency;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::formula::ComputedAccountName;
using ledgercore::ledger::IdempotencyKey;
using ledgercore::ledger::Ledger;
using ledgercore::ledger::PostingMetadata;
using ledgercore::posting::commit;
using ledgercore::posting::post;
using ledgercore::posting::PreparedPosting;
using ledgercore::posting::prepare;

namespace {

std::chrono::system_clock::time_point day(int n) {
    return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * n);
}

Money usd(long long major) {
    return Money::fromMajorUnits(major, 0, Currency("USD"));
}

// Runs operation with the n-th allocation failing, for n = 0, 1, 2, ...,
// calling verifyUnchanged() after each injected failure, until operation
// succeeds. Returns the number of injected failures, which must be
// positive: every operation under test allocates, so a run that injected
// nothing would have verified nothing.
int runWithEveryAllocationFailing(const std::function<void()>& operation,
                                  const std::function<void()>& verifyUnchanged) {
    for (int failures = 0; failures < 10000; ++failures) {
        g_allocationsUntilFailure = failures;
        try {
            operation();
            g_allocationsUntilFailure = -1;
            EXPECT_GT(failures, 0) << "no allocation failure was injected";
            return failures;
        } catch (const std::bad_alloc&) {
            g_allocationsUntilFailure = -1;
            verifyUnchanged();
        }
    }
    g_allocationsUntilFailure = -1;
    ADD_FAILURE() << "operation never completed";
    return -1;
}

struct Books {
    ChartOfAccounts chart;
    Ledger ledger{Currency("USD")};
    AccountId cash{0};
    AccountId sales{0};
    AccountId rent{0};
    AccountId retained{0};
    Books() {
        cash = chart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset).id();
        retained = chart.addRootAccount(AccountCode("3100"), "Retained", AccountType::Equity).id();
        sales = chart.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue).id();
        rent = chart.addRootAccount(AccountCode("5000"), "Rent", AccountType::Expense).id();
        post(JournalEntry::create(day(1), "Sale", {JournalEntryLine::debit(cash, usd(100)),
                                                   JournalEntryLine::credit(sales, usd(100))}),
             chart, ledger);
    }
    std::vector<Money> balances() const {
        return {ledger.balance(cash), ledger.balance(sales), ledger.balance(rent), ledger.balance(retained)};
    }
};

} // namespace

TEST(AllocationFailureTest, PostingIsAllOrNothingUnderAllocationFailure) {
    Books books;
    const std::vector<Money> before = books.balances();
    // Rent has never been posted to: commit must insert a new balance key.
    const JournalEntry entry = JournalEntry::create(
        day(2), "Rent", {JournalEntryLine::debit(books.rent, usd(30)), JournalEntryLine::credit(books.cash, usd(30))});

    const int failures = runWithEveryAllocationFailing(
        [&] { post(entry, books.chart, books.ledger); },
        [&] {
            EXPECT_EQ(books.ledger.postedEntries().size(), 1u);
            EXPECT_EQ(books.balances(), before);
            EXPECT_FALSE(books.ledger.hasPostingHistory(books.rent));
        });

    EXPECT_GT(failures, 0);
    EXPECT_EQ(books.ledger.postedEntries().size(), 2u);
    EXPECT_EQ(books.ledger.balance(books.rent), usd(30));
    EXPECT_EQ(books.ledger.balance(books.cash), usd(70));
}

TEST(AllocationFailureTest, AFailedCommitLeavesThePreparedPostingIntactForRetry) {
    // A write-ahead log records a PreparedPosting before committing it, so
    // a commit that fails must not consume it: the very same object is
    // retried below after every injected failure, until it succeeds.
    Books books;
    const std::vector<Money> before = books.balances();
    const std::uint64_t revisionBefore = books.ledger.revision();
    PreparedPosting prepared = prepare(
        JournalEntry::create(day(2), "Rent", {JournalEntryLine::debit(books.rent, usd(30)),
                                              JournalEntryLine::credit(books.cash, usd(30))}),
        books.chart, books.ledger);

    const int failures = runWithEveryAllocationFailing(
        [&] { commit(std::move(prepared), books.chart, books.ledger); },
        [&] {
            EXPECT_EQ(books.ledger.postedEntries().size(), 1u);
            EXPECT_EQ(books.balances(), before);
            EXPECT_FALSE(books.ledger.hasPostingHistory(books.rent));
            EXPECT_EQ(books.ledger.revision(), revisionBefore);
            EXPECT_EQ(prepared.entry().description(), "Rent");  // NOLINT(bugprone-use-after-move)
            EXPECT_EQ(prepared.entry().lines().size(), 2u);     // NOLINT(bugprone-use-after-move)
        });

    EXPECT_GT(failures, 0);
    EXPECT_EQ(books.ledger.postedEntries().size(), 2u);
    EXPECT_EQ(books.ledger.postedEntries().back().entry().description(), "Rent");
    EXPECT_EQ(books.ledger.balance(books.rent), usd(30));
    EXPECT_EQ(books.ledger.balance(books.cash), usd(70));
}

TEST(AllocationFailureTest, AKeyedReversalIsAllOrNothingUnderAllocationFailure) {
    // Commit also indexes the key and the reversal. A failure after either
    // is indexed must remove it again -- and a leftover entry would point
    // at the PostingId the *next* posting gets, so each failure is followed
    // by a different posting before the indexes are checked.
    int injected = 0;
    for (int failures = 0;; ++failures) {
        ASSERT_LT(failures, 10000) << "operation never completed";
        Books books;
        const ledgercore::ledger::PostingId sale = books.ledger.postedEntries().front().id();
        const JournalEntry reversal = ledgercore::posting::reversalOf(books.ledger, sale, day(2), "Reverse");
        PostingMetadata metadata;
        metadata.idempotencyKey = IdempotencyKey("refund-1");
        metadata.reverses = sale;

        g_allocationsUntilFailure = failures;
        try {
            post(reversal, metadata, books.chart, books.ledger);
            g_allocationsUntilFailure = -1;
            EXPECT_EQ(books.ledger.reversalOf(sale), books.ledger.postedEntries().back().id());
            EXPECT_NE(books.ledger.findByIdempotencyKey(IdempotencyKey("refund-1")), nullptr);
            EXPECT_EQ(books.ledger.balance(books.cash), Money::zero(Currency("USD")));
            break;
        } catch (const std::bad_alloc&) {
            g_allocationsUntilFailure = -1;
            ++injected;
        }
        EXPECT_EQ(books.ledger.postedEntries().size(), 1u);
        post(JournalEntry::create(day(3), "Rent", {JournalEntryLine::debit(books.rent, usd(30)),
                                                   JournalEntryLine::credit(books.cash, usd(30))}),
             books.chart, books.ledger);
        EXPECT_EQ(books.ledger.findByIdempotencyKey(IdempotencyKey("refund-1")), nullptr) << "failure " << failures;
        EXPECT_FALSE(books.ledger.reversalOf(sale).has_value()) << "failure " << failures;
    }
    EXPECT_GT(injected, 0) << "no allocation failure was injected";
}

TEST(AllocationFailureTest, ClosingEntryIsAllOrNothingUnderAllocationFailure) {
    Books books;
    const std::vector<Money> before = books.balances();
    const JournalEntry closing = JournalEntry::createClosing(
        day(363), "Close", {JournalEntryLine::debit(books.sales, usd(100)), JournalEntryLine::credit(books.retained, usd(100))});

    runWithEveryAllocationFailing(
        [&] { post(closing, books.chart, books.ledger); },
        [&] {
            EXPECT_EQ(books.ledger.postedEntries().size(), 1u);
            EXPECT_EQ(books.ledger.closingEntryCount(), 0u);
            EXPECT_EQ(books.balances(), before);
        });

    EXPECT_EQ(books.ledger.closingEntryCount(), 1u);
    EXPECT_TRUE(books.ledger.balance(books.sales).isZero());
    EXPECT_EQ(books.ledger.balance(books.retained), usd(100));
}

TEST(AllocationFailureTest, AddingARootAccountIsAllOrNothingUnderAllocationFailure) {
    ChartOfAccounts chart;
    chart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);

    runWithEveryAllocationFailing(
        [&] { chart.addRootAccount(AccountCode("2000"), "Payable", AccountType::Liability); },
        [&] {
            // No index may refer to an account the chart does not own.
            EXPECT_EQ(chart.findByCode(AccountCode("2000")), nullptr);
            EXPECT_EQ(chart.rootAccounts().size(), 1u);
        });

    const Account* payable = chart.findByCode(AccountCode("2000"));
    ASSERT_NE(payable, nullptr);
    EXPECT_EQ(chart.findById(payable->id()), payable);
    EXPECT_EQ(chart.rootAccounts().size(), 2u);
}

TEST(AllocationFailureTest, AddingAChildAccountIsAllOrNothingUnderAllocationFailure) {
    ChartOfAccounts chart;
    Ledger ledger(Currency("USD"));
    Account& assets = chart.addRootAccount(AccountCode("1000"), "Assets", AccountType::Asset);

    runWithEveryAllocationFailing(
        [&] { ledgercore::posting::addChildAccount(chart, ledger, assets, AccountCode("1100"), "Cash"); },
        [&] {
            EXPECT_EQ(chart.findByCode(AccountCode("1100")), nullptr);
            EXPECT_TRUE(assets.isLeaf());
        });

    const Account* cash = chart.findByCode(AccountCode("1100"));
    ASSERT_NE(cash, nullptr);
    EXPECT_EQ(chart.findById(cash->id()), cash);
    EXPECT_EQ(cash->parent(), &assets);
    EXPECT_FALSE(assets.isLeaf());
}

TEST(AllocationFailureTest, DefiningAComputedAccountIsAllOrNothingUnderAllocationFailure) {
    ComputedAccountRegistry registry;
    registry.define(ComputedAccountName("Existing"), "#1000");

    runWithEveryAllocationFailing(
        [&] { registry.define(ComputedAccountName("Profit"), "#4000 - #5000"); },
        [&] {
            EXPECT_EQ(registry.find(ComputedAccountName("Profit")), nullptr);
            EXPECT_EQ(registry.definitions().size(), 1u);
        });

    ASSERT_NE(registry.find(ComputedAccountName("Profit")), nullptr);
    ASSERT_EQ(registry.definitions().size(), 2u);
    EXPECT_EQ(registry.definitions()[1]->name().value(), "Profit");
}

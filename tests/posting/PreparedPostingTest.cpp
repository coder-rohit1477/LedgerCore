// posting::prepare() / posting::commit(): the two halves of post(), split
// so a caller (e.g. a write-ahead log) can act between "this entry will
// certainly post" and "it is applied". The properties that matter:
//   - prepare() rejects exactly what post() rejects, and changes nothing;
//   - commit() of a fresh preparation is indistinguishable from post();
//   - commit() refuses (changing nothing) whenever the chart or ledger
//     changed in between, since that can invalidate the validation;
//   - a PreparedPosting commits at most once.
// Retry after a failed commit (std::bad_alloc) is covered by the
// allocation-failure tests, which need their own replaced operator new.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/DomainExceptions.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/LedgerExceptions.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"

namespace {

using ledgercore::domain::Account;
using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountId;
using ledgercore::domain::AccountType;
using ledgercore::domain::ChartOfAccounts;
using ledgercore::domain::Currency;
using ledgercore::domain::DuplicateAccountCodeException;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::domain::MoneyOverflowException;
using ledgercore::domain::Period;
using ledgercore::ledger::AccountingPeriodAlreadyClosedException;
using ledgercore::ledger::AccountingPeriodOverlapException;
using ledgercore::ledger::Ledger;
using ledgercore::ledger::PostingId;
using ledgercore::posting::AccountNotFoundException;
using ledgercore::posting::addChildAccount;
using ledgercore::posting::ClosedPeriodPostingException;
using ledgercore::posting::commit;
using ledgercore::posting::InvalidClosingEntryException;
using ledgercore::posting::InvalidPostingTargetException;
using ledgercore::posting::post;
using ledgercore::posting::PreparedPosting;
using ledgercore::posting::prepare;
using ledgercore::posting::StalePreparedPostingException;

std::chrono::system_clock::time_point day(int n) {
    return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * n);
}

Money usd(std::int64_t major) {
    return Money::fromMajorUnits(major, 0, Currency("USD"));
}

// A chart and ledger with Cash, Sales, Rent, and Retained Earnings, plus
// one posted sale, so balances and history are non-trivial.
struct Books {
    ChartOfAccounts chart;
    Ledger ledger{Currency("USD")};
    Account* cash = nullptr;
    Account* sales = nullptr;
    Account* rent = nullptr;
    Account* retained = nullptr;

    Books() {
        cash = &chart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        retained = &chart.addRootAccount(AccountCode("3100"), "Retained", AccountType::Equity);
        sales = &chart.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        rent = &chart.addRootAccount(AccountCode("5000"), "Rent", AccountType::Expense);
        post(sale(day(1), 100), chart, ledger);
    }

    JournalEntry sale(std::chrono::system_clock::time_point date, std::int64_t amount) const {
        return JournalEntry::create(date, "Sale", {JournalEntryLine::debit(cash->id(), usd(amount)),
                                                   JournalEntryLine::credit(sales->id(), usd(amount))});
    }

    JournalEntry rentPayment(std::chrono::system_clock::time_point date, std::int64_t amount) const {
        return JournalEntry::create(date, "Rent", {JournalEntryLine::debit(rent->id(), usd(amount)),
                                                   JournalEntryLine::credit(cash->id(), usd(amount))});
    }

    // Everything observable about the ledger, for "nothing changed" checks.
    struct Snapshot {
        std::vector<Money> balances;
        std::size_t entries;
        std::size_t closingEntries;
        std::uint64_t ledgerRevision;
        std::uint64_t chartRevision;
        bool operator==(const Snapshot& other) const {
            return balances == other.balances && entries == other.entries
                   && closingEntries == other.closingEntries && ledgerRevision == other.ledgerRevision
                   && chartRevision == other.chartRevision;
        }
    };

    Snapshot snapshot() const {
        return Snapshot{{ledger.balance(cash->id()), ledger.balance(sales->id()), ledger.balance(rent->id()),
                         ledger.balance(retained->id())},
                        ledger.postedEntries().size(),
                        ledger.closingEntryCount(),
                        ledger.revision(),
                        chart.revision()};
    }
};

// ---------------------------------------------------------------------
// prepare() validates and changes nothing
// ---------------------------------------------------------------------

TEST(PreparedPostingTest, PrepareChangesNothing) {
    Books books;
    const Books::Snapshot before = books.snapshot();

    const PreparedPosting prepared = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);

    EXPECT_EQ(books.snapshot(), before);
    EXPECT_FALSE(books.ledger.hasPostingHistory(books.rent->id()));
}

TEST(PreparedPostingTest, PreparedEntryIsTheEntryThatWillBePosted) {
    Books books;
    const JournalEntry entry = books.rentPayment(day(2), 30);

    const PreparedPosting prepared = prepare(entry, books.chart, books.ledger);

    EXPECT_EQ(prepared.entry().date(), entry.date());
    EXPECT_EQ(prepared.entry().description(), entry.description());
    EXPECT_EQ(prepared.entry().totalDebits(), entry.totalDebits());
    ASSERT_EQ(prepared.entry().lines().size(), entry.lines().size());
}

TEST(PreparedPostingTest, PrepareRejectsWhatPostRejects) {
    Books books;
    Account& group = books.chart.addRootAccount(AccountCode("2000"), "Liabilities", AccountType::Liability);
    addChildAccount(books.chart, books.ledger, group, AccountCode("2100"), "Payables");
    const Period closed(day(10), day(20));
    books.ledger.defineAccountingPeriod(closed);
    books.ledger.closeAccountingPeriod(closed);
    const Books::Snapshot before = books.snapshot();

    // Unknown account.
    EXPECT_THROW(prepare(JournalEntry::create(day(2), "x", {JournalEntryLine::debit(AccountId(999), usd(1)),
                                                             JournalEntryLine::credit(books.cash->id(), usd(1))}),
                         books.chart, books.ledger),
                 AccountNotFoundException);
    // Group (non-leaf) target.
    EXPECT_THROW(prepare(JournalEntry::create(day(2), "x", {JournalEntryLine::debit(books.cash->id(), usd(1)),
                                                             JournalEntryLine::credit(group.id(), usd(1))}),
                         books.chart, books.ledger),
                 InvalidPostingTargetException);
    // Dated inside a closed period.
    EXPECT_THROW(prepare(books.sale(day(15), 1), books.chart, books.ledger), ClosedPeriodPostingException);
    // Incomplete closing entry (sales is at 100, this closes only 40).
    EXPECT_THROW(prepare(JournalEntry::createClosing(day(30), "Close",
                                                     {JournalEntryLine::debit(books.sales->id(), usd(40)),
                                                      JournalEntryLine::credit(books.retained->id(), usd(40))}),
                         books.chart, books.ledger),
                 InvalidClosingEntryException);

    EXPECT_EQ(books.snapshot(), before);
}

TEST(PreparedPostingTest, PrepareCatchesBalanceOverflowBeforeAnythingIsApplied) {
    Books books;
    const Money huge = Money::ofMinorUnits(INT64_MAX - 1, Currency("USD"));
    // Cash already holds 100.00; adding almost INT64_MAX more overflows.
    const JournalEntry entry = JournalEntry::create(
        day(2), "Huge", {JournalEntryLine::debit(books.cash->id(), huge), JournalEntryLine::credit(books.sales->id(), huge)});
    const Books::Snapshot before = books.snapshot();

    EXPECT_THROW(prepare(entry, books.chart, books.ledger), MoneyOverflowException);
    EXPECT_EQ(books.snapshot(), before);
}

// ---------------------------------------------------------------------
// commit() of a fresh preparation is exactly post()
// ---------------------------------------------------------------------

TEST(PreparedPostingTest, PrepareThenCommitMatchesPost) {
    Books viaPost;
    Books viaSplit;
    const std::vector<JournalEntry> entries{viaPost.rentPayment(day(2), 30), viaPost.sale(day(3), 45),
                                            viaPost.rentPayment(day(4), 5)};

    for (const JournalEntry& entry : entries) {
        const PostingId expected = post(entry, viaPost.chart, viaPost.ledger);
        const PostingId actual = commit(prepare(entry, viaSplit.chart, viaSplit.ledger), viaSplit.chart, viaSplit.ledger);
        EXPECT_EQ(actual, expected);
    }

    EXPECT_EQ(viaSplit.snapshot(), viaPost.snapshot());
    EXPECT_EQ(viaSplit.ledger.balance(viaSplit.cash->id()), usd(100 - 30 + 45 - 5));
}

TEST(PreparedPostingTest, CommitAppliesAClosingEntry) {
    Books books;
    PreparedPosting prepared = prepare(JournalEntry::createClosing(
                                           day(30), "Close", {JournalEntryLine::debit(books.sales->id(), usd(100)),
                                                              JournalEntryLine::credit(books.retained->id(), usd(100))}),
                                       books.chart, books.ledger);

    commit(std::move(prepared), books.chart, books.ledger);

    EXPECT_EQ(books.ledger.closingEntryCount(), 1u);
    EXPECT_TRUE(books.ledger.balance(books.sales->id()).isZero());
    EXPECT_EQ(books.ledger.balance(books.retained->id()), usd(100));
}

// ---------------------------------------------------------------------
// commit() refuses a stale preparation, changing nothing
// ---------------------------------------------------------------------

TEST(PreparedPostingTest, CommitRefusesWhenAnotherPostingHappenedInBetween) {
    Books books;
    PreparedPosting prepared = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    post(books.sale(day(3), 10), books.chart, books.ledger);  // its computed balances are now wrong
    const Books::Snapshot before = books.snapshot();

    EXPECT_THROW(commit(std::move(prepared), books.chart, books.ledger), StalePreparedPostingException);

    EXPECT_EQ(books.snapshot(), before);
    // Preparing again against the current state works, with current balances.
    commit(prepare(books.rentPayment(day(2), 30), books.chart, books.ledger), books.chart, books.ledger);
    EXPECT_EQ(books.ledger.balance(books.cash->id()), usd(100 + 10 - 30));
}

TEST(PreparedPostingTest, CommitRefusesWhenATargetLeafBecameAGroupInBetween) {
    // The hazard the chart revision exists for: rent has no posting
    // history yet, so it may legally gain a child -- after which it is a
    // group account, which must never be posted to.
    Books books;
    PreparedPosting prepared = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    addChildAccount(books.chart, books.ledger, *books.rent, AccountCode("5010"), "Office rent");
    ASSERT_FALSE(books.rent->isLeaf());
    const Books::Snapshot before = books.snapshot();

    EXPECT_THROW(commit(std::move(prepared), books.chart, books.ledger), StalePreparedPostingException);

    EXPECT_EQ(books.snapshot(), before);
    EXPECT_FALSE(books.ledger.hasPostingHistory(books.rent->id()));
}

TEST(PreparedPostingTest, CommitRefusesWhenThePeriodWasClosedInBetween) {
    Books books;
    const Period january(day(0), day(31));
    books.ledger.defineAccountingPeriod(january);
    PreparedPosting prepared = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    books.ledger.closeAccountingPeriod(january);  // day 2 is now locked
    const Books::Snapshot before = books.snapshot();

    EXPECT_THROW(commit(std::move(prepared), books.chart, books.ledger), StalePreparedPostingException);

    EXPECT_EQ(books.snapshot(), before);
    EXPECT_THROW(prepare(books.rentPayment(day(2), 30), books.chart, books.ledger), ClosedPeriodPostingException);
}

TEST(PreparedPostingTest, CommitRefusesAnyInterveningChangeEvenAHarmlessOne) {
    // The check is deliberately conservative: it compares revisions rather
    // than re-deriving which changes could matter, so it cannot miss one.
    Books books;
    PreparedPosting afterRootAdded = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    books.chart.addRootAccount(AccountCode("6000"), "Unrelated", AccountType::Expense);
    EXPECT_THROW(commit(std::move(afterRootAdded), books.chart, books.ledger), StalePreparedPostingException);

    PreparedPosting afterPeriodDefined = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    books.ledger.defineAccountingPeriod(Period(day(100), day(200)));
    EXPECT_THROW(commit(std::move(afterPeriodDefined), books.chart, books.ledger), StalePreparedPostingException);

    EXPECT_FALSE(books.ledger.hasPostingHistory(books.rent->id()));
}

TEST(PreparedPostingTest, CommitRefusesADifferentChartOrLedger) {
    Books books;
    Books other;
    PreparedPosting forOtherLedger = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    PreparedPosting forOtherChart = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    const Books::Snapshot before = other.snapshot();

    EXPECT_THROW(commit(std::move(forOtherLedger), books.chart, other.ledger), StalePreparedPostingException);
    EXPECT_THROW(commit(std::move(forOtherChart), other.chart, books.ledger), StalePreparedPostingException);

    EXPECT_EQ(other.snapshot(), before);
    EXPECT_FALSE(books.ledger.hasPostingHistory(books.rent->id()));
}

// ---------------------------------------------------------------------
// A PreparedPosting commits at most once
// ---------------------------------------------------------------------

TEST(PreparedPostingTest, CommittingTwiceIsRefused) {
    Books books;
    PreparedPosting prepared = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    commit(std::move(prepared), books.chart, books.ledger);
    const Books::Snapshot before = books.snapshot();

    EXPECT_THROW(commit(std::move(prepared), books.chart, books.ledger), StalePreparedPostingException);  // NOLINT(bugprone-use-after-move)

    EXPECT_EQ(books.snapshot(), before);
    EXPECT_EQ(books.ledger.balance(books.rent->id()), usd(30));
}

TEST(PreparedPostingTest, AMovedFromPreparationCannotCommitButItsDestinationCan) {
    Books books;
    PreparedPosting original = prepare(books.rentPayment(day(2), 30), books.chart, books.ledger);
    PreparedPosting moved(std::move(original));

    EXPECT_THROW(commit(std::move(original), books.chart, books.ledger), StalePreparedPostingException);  // NOLINT(bugprone-use-after-move)
    commit(std::move(moved), books.chart, books.ledger);

    EXPECT_EQ(books.ledger.postedEntries().size(), 2u);
    EXPECT_EQ(books.ledger.balance(books.rent->id()), usd(30));
}

// ---------------------------------------------------------------------
// revision(): +1 on every successful change, unchanged on a failed one
// ---------------------------------------------------------------------

TEST(RevisionTest, LedgerRevisionCountsEverySuccessfulChange) {
    Books books;
    const std::uint64_t start = books.ledger.revision();

    post(books.rentPayment(day(2), 30), books.chart, books.ledger);
    EXPECT_EQ(books.ledger.revision(), start + 1);

    const Period period(day(10), day(20));
    books.ledger.defineAccountingPeriod(period);
    EXPECT_EQ(books.ledger.revision(), start + 2);

    books.ledger.closeAccountingPeriod(period);
    EXPECT_EQ(books.ledger.revision(), start + 3);
}

TEST(RevisionTest, LedgerRevisionIsUnchangedByAFailedChange) {
    Books books;
    const Period period(day(10), day(20));
    books.ledger.defineAccountingPeriod(period);
    books.ledger.closeAccountingPeriod(period);
    const std::uint64_t before = books.ledger.revision();

    EXPECT_THROW(post(books.sale(day(15), 1), books.chart, books.ledger), ClosedPeriodPostingException);
    EXPECT_THROW(books.ledger.defineAccountingPeriod(Period(day(12), day(30))), AccountingPeriodOverlapException);
    EXPECT_THROW(books.ledger.closeAccountingPeriod(period), AccountingPeriodAlreadyClosedException);

    EXPECT_EQ(books.ledger.revision(), before);
}

TEST(RevisionTest, ChartRevisionCountsEverySuccessfulChangeAndNoFailedOne) {
    ChartOfAccounts chart;
    const Ledger ledger(Currency("USD"));
    EXPECT_EQ(chart.revision(), 0u);

    Account& assets = chart.addRootAccount(AccountCode("1000"), "Assets", AccountType::Asset);
    EXPECT_EQ(chart.revision(), 1u);
    addChildAccount(chart, ledger, assets, AccountCode("1100"), "Cash");
    EXPECT_EQ(chart.revision(), 2u);

    EXPECT_THROW(chart.addRootAccount(AccountCode("1000"), "Duplicate", AccountType::Asset),
                 DuplicateAccountCodeException);
    EXPECT_THROW(addChildAccount(chart, ledger, assets, AccountCode("1100"), "Duplicate"),
                 DuplicateAccountCodeException);
    EXPECT_EQ(chart.revision(), 2u);
}

} // namespace

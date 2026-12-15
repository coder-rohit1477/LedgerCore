// The validate-only halves of every state-changing operation:
// ChartOfAccounts::checkCanAddRootAccount(), posting::checkCanAddChildAccount(),
// Ledger::checkCanDefineAccountingPeriod() / checkCanCloseAccountingPeriod(),
// ComputedAccountRegistry::checkCanDefine(), and closing::planClosing().
// A write-ahead log records a change after its check passes and before it
// is made, so a check must accept exactly what its operation accepts --
// otherwise the log would hold a change that cannot be applied, and
// replaying it would fail. Each test runs the check, then the operation,
// on the same state, and requires the same outcome: both succeed, or both
// throw the same exception type with the same message. A check must also
// change nothing.

#include <gtest/gtest.h>

#include <chrono>
#include <exception>
#include <functional>
#include <string>
#include <typeinfo>
#include <vector>

#include "ledgercore/closing/ClosingEngine.h"
#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/posting/PostingEngine.h"

namespace {

using ledgercore::computed::ComputedAccountRegistry;
using ledgercore::domain::Account;
using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountType;
using ledgercore::domain::ChartOfAccounts;
using ledgercore::domain::Currency;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::domain::Period;
using ledgercore::formula::ComputedAccountName;
using ledgercore::ledger::Ledger;

// "ok", or the exception's dynamic type and message.
std::string outcomeOf(const std::function<void()>& action) {
    try {
        action();
        return "ok";
    } catch (const std::exception& e) {
        return std::string(typeid(e).name()) + ": " + e.what();
    }
}

std::chrono::system_clock::time_point day(int n) {
    return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * n);
}

class MutationCheckTest : public ::testing::Test {
protected:
    MutationCheckTest() : ledger_(Currency("USD")) {
        cash_ = &chart_.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
        equity_ = &chart_.addRootAccount(AccountCode("3000"), "Retained earnings", AccountType::Equity);
        sales_ = &chart_.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
        expenses_ = &chart_.addRootAccount(AccountCode("5000"), "Expenses", AccountType::Expense);
    }

    Money usd(std::int64_t cents) const { return Money::ofMinorUnits(cents, Currency("USD")); }

    void postSale(int onDay) {
        ledgercore::posting::post(JournalEntry::create(day(onDay), "Sale",
                                                       {JournalEntryLine::debit(cash_->id(), usd(100)),
                                                        JournalEntryLine::credit(sales_->id(), usd(100))}),
                                  chart_, ledger_);
    }

    // Runs check, requires it to change nothing, then runs apply on the
    // same state and requires the same outcome. Returns that outcome.
    std::string expectSameOutcome(const std::function<void()>& check, const std::function<void()>& apply) {
        const std::uint64_t chartRevision = chart_.revision();
        const std::uint64_t ledgerRevision = ledger_.revision();
        const std::size_t definitions = computed_.definitions().size();
        const std::string checked = outcomeOf(check);
        EXPECT_EQ(chart_.revision(), chartRevision) << "the check changed the chart";
        EXPECT_EQ(ledger_.revision(), ledgerRevision) << "the check changed the ledger";
        EXPECT_EQ(computed_.definitions().size(), definitions) << "the check defined something";
        const std::string applied = outcomeOf(apply);
        EXPECT_EQ(checked, applied);
        return applied;
    }

    std::string expectSameRootOutcome(const std::string& code, const std::string& name) {
        return expectSameOutcome([&] { chart_.checkCanAddRootAccount(AccountCode(code), name); },
                                 [&] { chart_.addRootAccount(AccountCode(code), name, AccountType::Asset); });
    }

    std::string expectSameChildOutcome(Account& parent, const std::string& code, const std::string& name) {
        return expectSameOutcome(
            [&] { ledgercore::posting::checkCanAddChildAccount(chart_, ledger_, parent, AccountCode(code), name); },
            [&] { ledgercore::posting::addChildAccount(chart_, ledger_, parent, AccountCode(code), name); });
    }

    std::string expectSameDefineOutcome(const Period& period) {
        return expectSameOutcome([&] { ledger_.checkCanDefineAccountingPeriod(period); },
                                 [&] { ledger_.defineAccountingPeriod(period); });
    }

    std::string expectSameCloseOutcome(const Period& period) {
        return expectSameOutcome([&] { ledger_.checkCanCloseAccountingPeriod(period); },
                                 [&] { ledger_.closeAccountingPeriod(period); });
    }

    std::string expectSameComputedOutcome(const std::string& name, const std::string& formula) {
        return expectSameOutcome([&] { computed_.checkCanDefine(ComputedAccountName(name), formula); },
                                 [&] { computed_.define(ComputedAccountName(name), formula); });
    }

    ChartOfAccounts chart_;
    Ledger ledger_;
    ComputedAccountRegistry computed_;
    Account* cash_ = nullptr;
    Account* equity_ = nullptr;
    Account* sales_ = nullptr;
    Account* expenses_ = nullptr;
};

// ---------------------------------------------------------------------
// Accounts
// ---------------------------------------------------------------------

TEST_F(MutationCheckTest, RootAccountCheckAcceptsWhatAddAccepts) {
    EXPECT_EQ(expectSameRootOutcome("1100", "Bank"), "ok");
}

TEST_F(MutationCheckTest, RootAccountCheckRejectsWhatAddRejects) {
    EXPECT_NE(expectSameRootOutcome("1000", "Cash again"), "ok");  // duplicate code
    EXPECT_NE(expectSameRootOutcome("1200", ""), "ok");            // empty name
    EXPECT_NE(expectSameRootOutcome("1000", ""), "ok");            // both: same one reported first
}

TEST_F(MutationCheckTest, ChildAccountCheckAcceptsWhatAddAccepts) {
    EXPECT_EQ(expectSameChildOutcome(*cash_, "1010", "Petty cash"), "ok");
}

TEST_F(MutationCheckTest, ChildAccountCheckRejectsWhatAddRejects) {
    EXPECT_NE(expectSameChildOutcome(*cash_, "4000", "Duplicate"), "ok");
    EXPECT_NE(expectSameChildOutcome(*cash_, "1010", ""), "ok");

    ChartOfAccounts otherChart;
    Account& foreign = otherChart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    EXPECT_NE(expectSameChildOutcome(foreign, "1020", "Foreign child"), "ok");

    postSale(1);  // cash now has posting history and cannot become a group
    EXPECT_NE(expectSameChildOutcome(*cash_, "1030", "Too late"), "ok");
    EXPECT_NE(expectSameChildOutcome(*cash_, "4000", ""), "ok");  // several problems at once
}

TEST_F(MutationCheckTest, ChildAccountCheckEnforcesTheDepthLimit) {
    Account* deepest = expenses_;
    for (std::size_t depth = 1; depth < ChartOfAccounts::kMaxDepth; ++depth) {
        deepest = &ledgercore::posting::addChildAccount(chart_, ledger_, *deepest,
                                                       AccountCode("5000-" + std::to_string(depth)), "Level");
    }
    EXPECT_NE(expectSameChildOutcome(*deepest, "5000-too-deep", "Level"), "ok");
}

TEST_F(MutationCheckTest, ARejectedAccountDoesNotUseUpAnAccountId) {
    ChartOfAccounts fresh;
    fresh.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    EXPECT_ANY_THROW(fresh.addRootAccount(AccountCode("1100"), "", AccountType::Asset));
    EXPECT_ANY_THROW(fresh.addRootAccount(AccountCode("1000"), "Again", AccountType::Asset));
    const Account& added = fresh.addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset);

    ChartOfAccounts reference;
    reference.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    EXPECT_EQ(added.id(), reference.addRootAccount(AccountCode("1100"), "Bank", AccountType::Asset).id());
}

// ---------------------------------------------------------------------
// Accounting periods
// ---------------------------------------------------------------------

TEST_F(MutationCheckTest, PeriodChecksAcceptWhatTheOperationsAccept) {
    EXPECT_EQ(expectSameDefineOutcome(Period(day(0), day(31))), "ok");
    EXPECT_EQ(expectSameDefineOutcome(Period(day(31), day(59))), "ok");  // adjacent
    EXPECT_EQ(expectSameCloseOutcome(Period(day(0), day(31))), "ok");
}

TEST_F(MutationCheckTest, PeriodChecksRejectWhatTheOperationsReject) {
    ledger_.defineAccountingPeriod(Period(day(0), day(31)));
    EXPECT_NE(expectSameDefineOutcome(Period(day(0), day(31))), "ok");   // duplicate
    EXPECT_NE(expectSameDefineOutcome(Period(day(30), day(40))), "ok");  // overlap
    EXPECT_NE(expectSameCloseOutcome(Period(day(0), day(30))), "ok");    // no such period
    ledger_.closeAccountingPeriod(Period(day(0), day(31)));
    EXPECT_NE(expectSameCloseOutcome(Period(day(0), day(31))), "ok");    // already closed
}

// ---------------------------------------------------------------------
// Computed accounts
// ---------------------------------------------------------------------

TEST_F(MutationCheckTest, ComputedCheckAcceptsWhatDefineAccepts) {
    EXPECT_EQ(expectSameComputedOutcome("gross", "#4000 - #5000"), "ok");
    // A reference to an undefined computed account is only an evaluation
    // error, so both must accept it.
    EXPECT_EQ(expectSameComputedOutcome("later", "@undefined * 2"), "ok");
}

TEST_F(MutationCheckTest, ComputedCheckRejectsWhatDefineRejects) {
    computed_.define(ComputedAccountName("gross"), "#4000 - #5000");
    EXPECT_NE(expectSameComputedOutcome("gross", "#4000"), "ok");   // already defined
    EXPECT_NE(expectSameComputedOutcome("broken", "#4000 +"), "ok");  // syntax error
    EXPECT_NE(expectSameComputedOutcome("gross", "#4000 +"), "ok");   // both
}

// ---------------------------------------------------------------------
// Closing
// ---------------------------------------------------------------------

TEST_F(MutationCheckTest, PlanClosingRejectsWhatClosingRejects) {
    const auto planThenClose = [&](ledgercore::domain::AccountId retainedEarnings) {
        return expectSameOutcome(
            [&] { ledgercore::closing::planClosing(chart_, ledger_, retainedEarnings, day(10)); },
            [&] { ledgercore::closing::closeTemporaryAccounts(chart_, ledger_, retainedEarnings, day(10)); });
    };
    EXPECT_NE(planThenClose(equity_->id()), "ok");  // nothing to close yet
    postSale(1);
    EXPECT_NE(planThenClose(cash_->id()), "ok");    // not an Equity account
    EXPECT_NE(planThenClose(ledgercore::domain::AccountId(999)), "ok");
}

TEST_F(MutationCheckTest, PostingThePlannedEntryIsExactlyClosing) {
    postSale(1);
    const ledgercore::closing::ClosingPlan plan =
        ledgercore::closing::planClosing(chart_, ledger_, equity_->id(), day(10));
    EXPECT_TRUE(plan.entry.isClosing());
    EXPECT_EQ(plan.netIncome, usd(100));
    EXPECT_TRUE(ledger_.postedEntries().size() == 1) << "planning posted something";

    // The same close on an identical second ledger.
    ChartOfAccounts otherChart;
    Ledger otherLedger(Currency("USD"));
    Account& otherCash = otherChart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    Account& otherEquity = otherChart.addRootAccount(AccountCode("3000"), "Retained earnings", AccountType::Equity);
    Account& otherSales = otherChart.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
    otherChart.addRootAccount(AccountCode("5000"), "Expenses", AccountType::Expense);
    ledgercore::posting::post(JournalEntry::create(day(1), "Sale",
                                                   {JournalEntryLine::debit(otherCash.id(), usd(100)),
                                                    JournalEntryLine::credit(otherSales.id(), usd(100))}),
                              otherChart, otherLedger);
    const ledgercore::closing::ClosingResult closed =
        ledgercore::closing::closeTemporaryAccounts(otherChart, otherLedger, otherEquity.id(), day(10));

    EXPECT_EQ(ledgercore::posting::post(plan.entry, chart_, ledger_), closed.postingId);
    EXPECT_EQ(plan.netIncome, closed.netIncome);
    const JournalEntry& planned = ledger_.postedEntries().back().entry();
    const JournalEntry& actual = otherLedger.postedEntries().back().entry();
    EXPECT_EQ(planned.date(), actual.date());
    EXPECT_EQ(planned.description(), actual.description());
    ASSERT_EQ(planned.lines().size(), actual.lines().size());
    for (std::size_t i = 0; i < planned.lines().size(); ++i) {
        EXPECT_EQ(planned.lines()[i].accountId(), actual.lines()[i].accountId());
        EXPECT_EQ(planned.lines()[i].amount(), actual.lines()[i].amount());
        EXPECT_EQ(planned.lines()[i].isDebit(), actual.lines()[i].isDebit());
    }
}

} // namespace

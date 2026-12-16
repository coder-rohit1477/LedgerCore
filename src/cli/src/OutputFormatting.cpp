#include "OutputFormatting.h"

#include <iomanip>
#include <optional>
#include <string>

#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/DateFormatting.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/reporting/ReportLine.h"

namespace ledgercore::cli {

namespace {

constexpr int kCodeWidth = 10;
constexpr int kNameWidth = 24;
constexpr int kAmountWidth = 18;

std::string accountTypeToString(domain::AccountType type) {
    switch (type) {
        case domain::AccountType::Asset:
            return "asset";
        case domain::AccountType::Liability:
            return "liability";
        case domain::AccountType::Equity:
            return "equity";
        case domain::AccountType::Revenue:
            return "revenue";
        case domain::AccountType::Expense:
            return "expense";
    }
    return "unknown";
}

void printSection(std::ostream& out, const reporting::ReportSection& section) {
    out << section.label() << ":\n";
    for (const reporting::ReportLine& line : section.lines()) {
        out << "  " << std::left << std::setw(kCodeWidth) << line.accountCode().value() << std::setw(kNameWidth)
            << line.accountName() << std::right << std::setw(kAmountWidth) << line.amount().toString() << "\n";
    }
    out << "  " << std::left << std::setw(kCodeWidth + kNameWidth) << "Total" << std::right
        << std::setw(kAmountWidth) << section.total().toString() << "\n";
}

} // namespace

void printTrialBalance(std::ostream& out, const trialbalance::TrialBalance& trialBalance) {
    out << "Trial Balance (" << trialBalance.currency().code() << ")\n";
    out << std::left << std::setw(kCodeWidth) << "CODE" << std::setw(kNameWidth) << "NAME" << std::right
        << std::setw(kAmountWidth) << "DEBIT" << std::setw(kAmountWidth) << "CREDIT" << "\n";
    for (const trialbalance::TrialBalanceLine& line : trialBalance.lines()) {
        out << std::left << std::setw(kCodeWidth) << line.accountCode().value() << std::setw(kNameWidth)
            << line.accountName() << std::right << std::setw(kAmountWidth) << line.debit().toString()
            << std::setw(kAmountWidth) << line.credit().toString() << "\n";
    }
    out << std::left << std::setw(kCodeWidth + kNameWidth) << "TOTAL" << std::right << std::setw(kAmountWidth)
        << trialBalance.totalDebits().toString() << std::setw(kAmountWidth) << trialBalance.totalCredits().toString()
        << "\n";
}

void printBalanceSheet(std::ostream& out, const reporting::BalanceSheet& balanceSheet,
                       const reporting::IncomeStatement& incomeStatement) {
    out << "Balance Sheet (" << balanceSheet.currency().code() << ")\n";
    printSection(out, balanceSheet.assets());
    printSection(out, balanceSheet.liabilities());
    printSection(out, balanceSheet.equity());

    const domain::Money& netIncome = incomeStatement.netIncome();
    const domain::Money liabilitiesEquityAndNetIncome =
        balanceSheet.liabilities().total() + balanceSheet.equity().total() + netIncome;
    out << "Current-period earnings:\n";
    out << "  " << std::left << std::setw(kCodeWidth + kNameWidth) << "Net Income (unclosed)" << std::right
        << std::setw(kAmountWidth) << netIncome.toString() << "\n";
    out << std::left << std::setw(kCodeWidth + kNameWidth + 2) << "Liabilities + Equity + Net Income" << std::right
        << std::setw(kAmountWidth) << liabilitiesEquityAndNetIncome.toString() << "\n";
}

void printIncomeStatement(std::ostream& out, const reporting::IncomeStatement& incomeStatement) {
    out << "Income Statement (" << incomeStatement.currency().code() << ")\n";
    printSection(out, incomeStatement.revenue());
    printSection(out, incomeStatement.expenses());
    out << std::left << std::setw(kCodeWidth + kNameWidth) << "Net Income" << std::right << std::setw(kAmountWidth)
        << incomeStatement.netIncome().toString() << "\n";
}

void printAccountList(std::ostream& out, const domain::ChartOfAccounts& chart, bool tree) {
    chart.forEachAccountPreOrder([&out, tree](const domain::Account& account, std::size_t depth) {
        if (tree) {
            out << std::string((depth - 1) * 2, ' ') << account.code().value() << "  " << account.name() << "\n";
        } else {
            out << std::left << std::setw(kCodeWidth) << account.code().value() << std::setw(kNameWidth)
                << account.name() << std::setw(11) << accountTypeToString(account.type())
                << (account.isLeaf() ? "leaf" : "group") << "\n";
        }
    });
}

void printAccountDetail(std::ostream& out, const domain::Account& account) {
    out << "code:   " << account.code().value() << "\n";
    out << "name:   " << account.name() << "\n";
    out << "type:   " << accountTypeToString(account.type()) << "\n";
    out << "id:     " << account.id().value() << "\n";
    out << "kind:   " << (account.isLeaf() ? "leaf" : "group") << (account.isRoot() ? ", root" : "") << "\n";
    if (account.parent() != nullptr) {
        out << "parent: " << account.parent()->code().value() << "\n";
    }
}

void printAccountingPeriods(std::ostream& out, const ledger::Ledger& ledger) {
    if (ledger.accountingPeriods().empty()) {
        out << "no accounting periods defined\n";
        return;
    }
    out << std::left << std::setw(kCodeWidth + 2) << "START" << std::setw(kCodeWidth + 2) << "END (excl.)"
        << "STATE\n";
    for (const ledger::AccountingPeriod& period : ledger.accountingPeriods()) {
        out << std::left << std::setw(kCodeWidth + 2) << domain::formatUtc(period.period().start())
            << std::setw(kCodeWidth + 2) << domain::formatUtc(period.period().end())
            << (period.isClosed() ? "closed" : "open") << "\n";
    }
}

void printJournal(std::ostream& out, const std::vector<ledger::PostedJournalEntry>& entries,
                  const domain::ChartOfAccounts& chart, const ledger::Ledger& ledger) {
    out << "Journal (" << ledger.currency().code() << "): " << entries.size()
        << (entries.size() == 1 ? " entry" : " entries") << "\n";
    for (const ledger::PostedJournalEntry& posted : entries) {
        const domain::JournalEntry& entry = posted.entry();
        out << "#" << posted.id().value() << "  " << domain::formatUtc(entry.date()) << "  "
            << (entry.isClosing() ? "closing" : "standard") << "  \"" << entry.description() << "\"";
        if (const std::optional<ledger::IdempotencyKey>& key = posted.idempotencyKey()) {
            out << "  key " << key->value();
        }
        if (const std::optional<ledger::PostingId> original = posted.reverses()) {
            out << "  reverses #" << original->value();
        }
        if (const std::optional<ledger::PostingId> reversal = ledger.reversalOf(posted.id())) {
            out << "  reversed by #" << reversal->value();
        }
        out << "\n";
        for (const domain::JournalEntryLine& line : entry.lines()) {
            const domain::Account* account = chart.findById(line.accountId());
            const std::string code = account != nullptr ? account->code().value() : "?";
            const std::string name = account != nullptr ? account->name() : "(unknown account)";
            out << "  " << std::left << std::setw(8) << (line.isDebit() ? "DEBIT" : "CREDIT") << std::setw(kCodeWidth)
                << code << std::setw(kNameWidth) << name << std::right << std::setw(kAmountWidth)
                << line.amount().toString() << "\n";
        }
    }
}

} // namespace ledgercore::cli

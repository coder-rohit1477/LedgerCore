#include "CommandExecution.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "CommandParser.h"
#include "InputParsing.h"
#include "LedgerSession.h"
#include "OutputFormatting.h"

#include "ledgercore/closing/ClosingEngine.h"
#include "ledgercore/journalquery/JournalQuery.h"
#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/computed/LedgerAccountResolver.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/DomainExceptions.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/formula/Evaluator.h"
#include "ledgercore/formula/Parser.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/persistence/SessionStore.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"
#include "ledgercore/reporting/BalanceSheet.h"
#include "ledgercore/reporting/IncomeStatement.h"
#include "ledgercore/trialbalance/TrialBalance.h"

namespace ledgercore::cli {
namespace {


// Resolves a user-typed account code to the Account it names, or throws
// posting::AccountNotFoundException -- the same exception posting::post()
// itself would throw for an unresolvable AccountId, reused here because a
// debit/credit line can only be constructed with an AccountId (see
// JournalEntryLine::debit()/credit()), so this resolution has to happen in
// CLI code before posting can even be attempted, but it represents exactly
// the same accounting-level fact.
const domain::Account& resolvePostingAccount(const LedgerSession& session, const std::string& codeText) {
    const domain::AccountCode code = parseAccountCode(codeText);
    const domain::Account* account = session.chart().findByCode(code);
    if (account == nullptr) {
        throw posting::AccountNotFoundException("No account found for AccountCode " + code.value());
    }
    return *account;
}

void executeAccountCreateRoot(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const domain::AccountType type = parseAccountType(pc.type);
    const domain::AccountCode code = parseAccountCode(pc.code);
    const domain::Account& account = session.addRootAccount(code, pc.name, type);
    out << "created root account " << account.code().value() << " \"" << account.name() << "\"\n";
}

void executeAccountCreateChild(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const domain::AccountCode parentCode = parseAccountCode(pc.parentCode);
    const domain::Account* parent = session.chart().findByCode(parentCode);
    if (parent == nullptr) {
        throw CliUsageError("no such parent account: '" + pc.parentCode + "'");
    }
    const domain::AccountCode code = parseAccountCode(pc.code);
    // Ledger-aware: rejects a parent that already has posting history,
    // which plain ChartOfAccounts::addChildAccount() cannot know about.
    // Held by pointer: the returned Account lives in the chart, but GCC's
    // -Wdangling-reference heuristic flags binding a reference returned
    // from a call that takes by-value temporaries (code, name).
    const domain::Account* const account = &session.addChildAccount(*parent, code, pc.name);
    out << "created child account " << account->code().value() << " \"" << account->name() << "\" under "
        << parent->code().value() << "\n";
}

void executeAccountList(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    printAccountList(out, session.chart(), pc.tree);
}

void executeAccountShow(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const domain::AccountCode code = parseAccountCode(pc.code);
    const domain::Account* account = session.chart().findByCode(code);
    if (account == nullptr) {
        throw CliUsageError("no such account: '" + pc.code + "'");
    }
    printAccountDetail(out, *account);
}

// The metadata a post/reverse command's flags ask for (reverse adds the
// entry it reverses).
ledger::PostingMetadata requestMetadata(const ParsedCommand& pc) {
    ledger::PostingMetadata metadata;
    if (!pc.idempotencyKey.empty()) {
        metadata.idempotencyKey = ledger::IdempotencyKey(pc.idempotencyKey);
    }
    return metadata;
}

// A retried request: success, since what it asked for is done -- but say
// that this run changed nothing.
void printReplay(std::ostream& out, const posting::PostingOutcome& outcome, const ParsedCommand& pc) {
    out << "entry #" << outcome.id.value() << " was already posted with key '" << pc.idempotencyKey
        << "'; nothing changed\n";
}

// An entry number as 'journal' prints it, without the '#': 1 or more.
ledger::PostingId parseEntryNumber(const std::string& text) {
    const bool digitsOnly = !text.empty() && text.size() <= 19
                            && text.find_first_not_of("0123456789") == std::string::npos;
    const std::uint64_t value = digitsOnly ? std::stoull(text) : 0;
    if (value == 0) {
        throw CliUsageError("invalid entry number: '" + text + "' (expected a number such as 12, as 'journal' shows it)");
    }
    return ledger::PostingId(value);
}

void executePost(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const std::chrono::system_clock::time_point date = parseDate(pc.date);

    std::vector<domain::JournalEntryLine> lines;
    lines.reserve(pc.lines.size());
    for (const PostingLineArg& arg : pc.lines) {
        const domain::Account& account = resolvePostingAccount(session, arg.accountCode);
        const domain::Money amount = parseAmount(arg.amountText, session.currency());
        lines.push_back(arg.isDebit ? domain::JournalEntryLine::debit(account.id(), amount)
                                     : domain::JournalEntryLine::credit(account.id(), amount));
    }

    const domain::JournalEntry entry = domain::JournalEntry::create(date, pc.description, std::move(lines));
    const posting::PostingOutcome outcome = session.submit(entry, requestMetadata(pc));
    if (outcome.replayed) {
        printReplay(out, outcome, pc);
        return;
    }
    out << "posted entry #" << outcome.id.value() << "\n";
}

void executeReverse(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const ledger::PostingId original = parseEntryNumber(pc.entryNumber);
    const std::string description =
        pc.description.empty() ? "Reversal of entry #" + std::to_string(original.value()) : pc.description;
    ledger::PostingMetadata metadata = requestMetadata(pc);
    metadata.reverses = original;
    const domain::JournalEntry entry = posting::reversalOf(session.ledger(), original, parseDate(pc.date), description);
    const posting::PostingOutcome outcome = session.submit(entry, metadata);
    if (outcome.replayed) {
        printReplay(out, outcome, pc);
        return;
    }
    out << "posted entry #" << outcome.id.value() << ", reversing entry #" << original.value() << "\n";
}

trialbalance::TrialBalance buildTrialBalance(const ParsedCommand& pc, LedgerSession& session) {
    if (!pc.asOf.empty()) {
        return trialbalance::TrialBalance::generateAsOf(session.chart(), session.ledger(), parseDate(pc.asOf));
    }
    if (!pc.from.empty()) {
        const domain::Period period(parseDate(pc.from), parseDate(pc.to));
        return trialbalance::TrialBalance::generateForPeriod(session.chart(), session.ledger(), period);
    }
    return trialbalance::TrialBalance::generate(session.chart(), session.ledger());
}

void executeTrialBalance(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    printTrialBalance(out, buildTrialBalance(pc, session));
}

void executeBalanceSheet(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const trialbalance::TrialBalance tb = pc.asOf.empty()
                                               ? trialbalance::TrialBalance::generate(session.chart(), session.ledger())
                                               : trialbalance::TrialBalance::generateAsOf(
                                                     session.chart(), session.ledger(), parseDate(pc.asOf));
    printBalanceSheet(out, reporting::BalanceSheet::generate(tb), reporting::IncomeStatement::generate(tb));
}

// An income statement reports operating activity, so closing entries
// (which only move already-earned results into retained earnings) are
// excluded -- closing a period never erases that period's income
// statement. Trial balance and balance sheet keep including them.
trialbalance::TrialBalance buildIncomeStatementTrialBalance(const ParsedCommand& pc, LedgerSession& session) {
    if (!pc.from.empty()) {
        const domain::Period period(parseDate(pc.from), parseDate(pc.to));
        return trialbalance::TrialBalance::generateForPeriod(session.chart(), session.ledger(), period,
                                                             trialbalance::ClosingEntries::Exclude);
    }
    return trialbalance::TrialBalance::generate(session.chart(), session.ledger(),
                                                trialbalance::ClosingEntries::Exclude);
}

void executeIncomeStatement(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    printIncomeStatement(out, reporting::IncomeStatement::generate(buildIncomeStatementTrialBalance(pc, session)));
}

// Resolves `@name` in a one-off formula through the session's computed
// accounts, so each one is evaluated with the registry's own cycle,
// unknown-name and depth checks.
class SessionComputedAccountResolver : public formula::ComputedAccountResolver {
public:
    SessionComputedAccountResolver(const computed::ComputedAccountRegistry& registry,
                                   const formula::AccountResolver& accounts)
        : registry_(registry), accounts_(accounts) {}

    domain::Money resolve(const formula::ComputedAccountName& name) const override {
        return registry_.evaluate(name, accounts_);
    }

private:
    const computed::ComputedAccountRegistry& registry_;
    const formula::AccountResolver& accounts_;
};

void executeFormulaEval(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const formula::AstNodePtr ast = formula::parse(pc.expression);
    const computed::LedgerAccountResolver resolver(session.chart(), session.ledger());
    const SessionComputedAccountResolver computedResolver(session.computedAccounts(), resolver);
    const formula::FormulaValue result = formula::evaluate(*ast, resolver, computedResolver);
    if (result.isMoney()) {
        out << result.asMoney().toString() << "\n";
    } else {
        out << result.asScalar().toString() << "\n";
    }
}

void executeComputedDefine(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    session.defineComputedAccount(formula::ComputedAccountName(pc.computedName), pc.expression);
    out << "defined computed account " << pc.computedName << "\n";
}

void executeComputedList(LedgerSession& session, std::ostream& out) {
    for (const computed::ComputedAccountDefinition* definition : session.computedAccounts().definitions()) {
        out << definition->name().value() << " = " << definition->formulaSource() << "\n";
    }
}

void executeComputedEval(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const computed::LedgerAccountResolver resolver(session.chart(), session.ledger());
    const domain::Money result =
        session.computedAccounts().evaluate(formula::ComputedAccountName(pc.computedName), resolver);
    out << result.toString() << "\n";
}

void executeSave(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    persistence::save(session.chart(), session.ledger(), session.computedAccounts(), pc.path);
    out << "Saved LedgerCore session to \"" << pc.path << "\".\n";
}

void executeLoad(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    if (session.dataDirectory() != nullptr) {
        throw CliUsageError("'load' is not available with --data-dir: the data directory is the ledger (run "
                            "ledgercore without --data-dir to work with a snapshot file)");
    }
    // persistence::load() does every fallible step (parsing, replaying
    // through posting::post()) before it ever returns -- if it throws,
    // execution never reaches replaceState(), and the session is left
    // completely untouched. Only a successful return here can possibly
    // reach the unconditionally-noexcept swap.
    persistence::LoadedSession loaded = persistence::load(pc.path);
    session.replaceState(std::move(loaded));
    out << "Loaded LedgerCore session from \"" << pc.path << "\".\n";
}

void executeClose(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    const domain::Account& retainedEarnings = resolvePostingAccount(session, pc.retainedEarningsCode);
    const std::chrono::system_clock::time_point cutoff = parseDate(pc.asOf);
    // closing::closeTemporaryAccounts(), with the entry posted through the
    // session so a durable session logs it.
    const closing::ClosingPlan plan =
        closing::planClosing(session.chart(), session.ledger(), retainedEarnings.id(), cutoff);
    const ledger::PostingId postingId = session.post(plan.entry);
    out << "posted closing entry #" << postingId.value() << " into " << retainedEarnings.code().value()
        << " as of " << pc.asOf << " (net income " << plan.netIncome.toString() << ")\n";
}

domain::Period parsePeriodArgs(const ParsedCommand& pc) {
    return domain::Period(parseDate(pc.periodStart), parseDate(pc.periodEnd));
}

void executePeriodCreate(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    session.defineAccountingPeriod(parsePeriodArgs(pc));
    out << "created accounting period [" << pc.periodStart << ", " << pc.periodEnd << ") (open)\n";
}

void executePeriodClose(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    session.closeAccountingPeriod(parsePeriodArgs(pc));
    out << "closed accounting period [" << pc.periodStart << ", " << pc.periodEnd
        << "): postings dated inside it are now rejected\n";
}

// Translates flags into a journalquery::JournalQuery; all filtering is the
// library's.
void executeJournal(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    journalquery::JournalQuery query;
    if (!pc.from.empty()) {
        query = query.withDateRange(domain::Period(parseDate(pc.from), parseDate(pc.to)));
    }
    if (!pc.code.empty()) {
        const domain::Account* account = session.chart().findByCode(parseAccountCode(pc.code));
        if (account == nullptr) {
            throw CliUsageError("no such account: '" + pc.code + "'");
        }
        query = query.withAccount(account->id());
    }
    if (pc.standardOnly) {
        query = query.withKind(journalquery::EntryKindFilter::StandardOnly);
    } else if (pc.closingOnly) {
        query = query.withKind(journalquery::EntryKindFilter::ClosingOnly);
    }
    printJournal(out, journalquery::findJournalEntries(session.ledger(), query), session.chart(), session.ledger());
}

void executeCheckpoint(LedgerSession& session, std::ostream& out) {
    persistence::DataDirectory* directory = session.dataDirectory();
    if (directory == nullptr) {
        throw CliUsageError("'checkpoint' needs a data directory (run ledgercore with --data-dir <dir>)");
    }
    if (directory->checkpoint()) {
        out << "checkpoint: snapshot of change " << directory->lastCheckpoint() << " written, log restarted\n";
    } else {
        out << "checkpoint: no change since the last checkpoint (change " << directory->lastCheckpoint() << ")\n";
    }
}

void execute(const ParsedCommand& pc, LedgerSession& session, std::ostream& out) {
    switch (pc.kind) {
        case CommandKind::AccountCreateRoot:
            executeAccountCreateRoot(pc, session, out);
            return;
        case CommandKind::AccountCreateChild:
            executeAccountCreateChild(pc, session, out);
            return;
        case CommandKind::AccountList:
            executeAccountList(pc, session, out);
            return;
        case CommandKind::AccountShow:
            executeAccountShow(pc, session, out);
            return;
        case CommandKind::Post:
            executePost(pc, session, out);
            return;
        case CommandKind::Reverse:
            executeReverse(pc, session, out);
            return;
        case CommandKind::TrialBalance:
            executeTrialBalance(pc, session, out);
            return;
        case CommandKind::BalanceSheet:
            executeBalanceSheet(pc, session, out);
            return;
        case CommandKind::IncomeStatement:
            executeIncomeStatement(pc, session, out);
            return;
        case CommandKind::FormulaEval:
            executeFormulaEval(pc, session, out);
            return;
        case CommandKind::ComputedDefine:
            executeComputedDefine(pc, session, out);
            return;
        case CommandKind::ComputedList:
            executeComputedList(session, out);
            return;
        case CommandKind::ComputedEval:
            executeComputedEval(pc, session, out);
            return;
        case CommandKind::Save:
            executeSave(pc, session, out);
            return;
        case CommandKind::Load:
            executeLoad(pc, session, out);
            return;
        case CommandKind::Close:
            executeClose(pc, session, out);
            return;
        case CommandKind::PeriodCreate:
            executePeriodCreate(pc, session, out);
            return;
        case CommandKind::PeriodClose:
            executePeriodClose(pc, session, out);
            return;
        case CommandKind::PeriodList:
            printAccountingPeriods(out, session.ledger());
            return;
        case CommandKind::Journal:
            executeJournal(pc, session, out);
            return;
        case CommandKind::Checkpoint:
            executeCheckpoint(session, out);
            return;
        case CommandKind::Exit:
            return;
    }
}

} // namespace

std::optional<int> runOneLine(const std::string& line, LedgerSession& session, std::ostream& out, std::ostream& err,
                               bool exitOnFailure) {
    std::optional<ParsedCommand> parsed;
    try {
        parsed = parseLine(line);
    } catch (const CliUsageError& e) {
        err << "error: " << e.what() << "\n";
        return exitOnFailure ? std::optional<int>(1) : std::nullopt;
    }

    if (!parsed) {
        return std::nullopt;
    }
    if (parsed->kind == CommandKind::Exit) {
        return 0;
    }

    try {
        execute(*parsed, session, out);
    } catch (const CliUsageError& e) {
        err << "error: " << e.what() << "\n";
        return exitOnFailure ? std::optional<int>(1) : std::nullopt;
    } catch (const persistence::PersistenceException& e) {
        // A snapshot problem (unreadable file, malformed record, unsupported
        // version) is an infrastructure/usage-level failure, not an
        // accounting-rule violation -- persistence::PersistenceException is
        // deliberately not a ledgercore::LedgerException (see
        // PersistenceExceptions.h), so it needs its own clause here rather
        // than falling into the LedgerException handler below, and is
        // mapped to the same exit code as CliUsageError.
        err << "error: " << e.what() << "\n";
        return exitOnFailure ? std::optional<int>(1) : std::nullopt;
    } catch (const ledgercore::LedgerException& e) {
        err << "error: " << e.what() << "\n";
        return exitOnFailure ? std::optional<int>(2) : std::nullopt;
    }
    return std::nullopt;
}

} // namespace ledgercore::cli

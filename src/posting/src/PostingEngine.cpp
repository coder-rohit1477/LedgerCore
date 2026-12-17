#include "ledgercore/posting/PostingEngine.h"

#include <chrono>
#include <optional>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/DateFormatting.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/NormalBalance.h"
#include "ledgercore/ledger/LedgerExceptions.h"
#include "ledgercore/ledger/PostedJournalEntry.h"
#include "ledgercore/posting/PostingExceptions.h"

namespace ledgercore::posting {

namespace {

bool isTemporary(domain::AccountType type) noexcept {
    return type == domain::AccountType::Revenue || type == domain::AccountType::Expense;
}

// Structural shape of a Closing entry, checked before anything is
// computed: only Revenue/Expense/Equity accounts, each account on at most
// one line, at most one Equity account (the retained-earnings
// destination), and at least one Revenue/Expense account.
void ensureClosingEntryShape(const std::vector<const domain::Account*>& resolvedAccounts) {
    bool touchesTemporaryAccount = false;
    const domain::Account* equityAccount = nullptr;
    std::unordered_map<std::uint64_t, bool> seen;
    for (const domain::Account* account : resolvedAccounts) {
        if (!seen.emplace(account->id().value(), true).second) {
            throw InvalidClosingEntryException("A closing entry may reference each account only once, not "
                                               + account->code().value() + " twice");
        }
        const domain::AccountType type = account->type();
        if (isTemporary(type)) {
            touchesTemporaryAccount = true;
        } else if (type == domain::AccountType::Equity) {
            if (equityAccount != nullptr) {
                throw InvalidClosingEntryException("A closing entry may transfer to only one Equity account, not "
                                                   + equityAccount->code().value() + " and "
                                                   + account->code().value());
            }
            equityAccount = account;
        } else {
            throw InvalidClosingEntryException("A closing entry may only post to Revenue, Expense, and Equity "
                                               "accounts, not to account "
                                               + account->code().value());
        }
    }
    if (!touchesTemporaryAccount) {
        throw InvalidClosingEntryException("A closing entry must close at least one Revenue or Expense account");
    }
}

// Completeness of a Closing entry: with its effects applied, every
// Revenue/Expense account must have a zero balance counting all posted
// entries dated before entry.closingCutoff() -- i.e. the entry closes
// each temporary account exactly (no partial, reversed, or extra
// amounts) and leaves none behind. Balances are replayed from the
// Ledger's history with domain::signedEffect(), the same effect
// calculation post() itself uses. Combined with ensureClosingEntryShape(),
// this pins the entry to exactly what closing::closeTemporaryAccounts()
// would post for the same cutoff; the only free choice is which Equity
// account receives the result.
void ensureClosingEntryIsComplete(const domain::JournalEntry& entry, const domain::ChartOfAccounts& chart,
                                  const ledger::Ledger& ledger,
                                  const std::vector<std::pair<domain::AccountId, domain::Money>>& deltas) {
    const std::chrono::system_clock::time_point cutoff = entry.closingCutoff();

    std::unordered_map<std::uint64_t, domain::Money> temporaryBalances;
    const auto accumulate = [&temporaryBalances](domain::AccountId accountId, const domain::Money& effect) {
        auto it = temporaryBalances.find(accountId.value());
        if (it == temporaryBalances.end()) {
            temporaryBalances.emplace(accountId.value(), effect);
        } else {
            it->second = it->second + effect;
        }
    };

    for (const ledger::PostedJournalEntry& posted : ledger.postedEntries()) {
        if (!(posted.entry().date() < cutoff)) {
            continue;
        }
        for (const domain::JournalEntryLine& line : posted.entry().lines()) {
            const domain::Account* account = chart.findById(line.accountId());
            if (account != nullptr && isTemporary(account->type())) {
                accumulate(line.accountId(), domain::signedEffect(account->type(), line.side(), line.amount()));
            }
        }
    }
    for (const auto& [accountId, delta] : deltas) {
        const domain::Account* account = chart.findById(accountId);
        if (account != nullptr && isTemporary(account->type())) {
            accumulate(accountId, delta);
        }
    }

    // Report the offending account with the lowest AccountCode (the order
    // TrialBalance and every listing use), never whichever one the hash map
    // happens to yield first, so the same entry always produces the same
    // message.
    const domain::Account* offender = nullptr;
    const domain::Money* offendingBalance = nullptr;
    for (const auto& [accountIdValue, balance] : temporaryBalances) {
        if (balance.isZero()) {
            continue;
        }
        const domain::Account* account = chart.findById(domain::AccountId(accountIdValue));
        if (account == nullptr) {
            continue;  // unreachable: only chart-resolved accounts are accumulated
        }
        if (offender == nullptr || account->code().value() < offender->code().value()) {
            offender = account;
            offendingBalance = &balance;
        }
    }
    if (offender != nullptr) {
        throw InvalidClosingEntryException(
            "A closing entry must bring every Revenue and Expense account to zero as of its cutoff; account "
            + offender->code().value() + " would be left at " + offendingBalance->toString());
    }
}

// Throws unless entry, posted with reverses = original, is a valid
// reversal (see prepare()).
void ensureValidReversal(const domain::JournalEntry& entry, ledger::PostingId original, const ledger::Ledger& ledger) {
    const std::string originalText = "posting #" + std::to_string(original.value());
    const ledger::PostedJournalEntry* posted = ledger.findPosting(original);
    if (posted == nullptr) {
        throw UnknownPostingException("No " + originalText + " to reverse");
    }
    if (const std::optional<ledger::PostingId> reversal = ledger.reversalOf(original)) {
        throw PostingAlreadyReversedException("Cannot reverse " + originalText + ": posting #"
                                              + std::to_string(reversal->value()) + " already reversed it");
    }
    if (posted->entry().isClosing()) {
        throw InvalidReversalException("Cannot reverse " + originalText
                                       + ": it is a closing entry (close the period again instead)");
    }
    if (const std::optional<ledger::PostingId> reversed = posted->reverses()) {
        throw InvalidReversalException("Cannot reverse " + originalText + ": it is itself a reversal (of posting #"
                                       + std::to_string(reversed->value()) + ")");
    }
    if (entry.isClosing()) {
        throw InvalidReversalException("A reversal of " + originalText + " cannot be a closing entry");
    }
    if (entry.date() < posted->entry().date()) {
        throw InvalidReversalException("A reversal of " + originalText + " cannot be dated before it ("
                                       + domain::formatUtc(posted->entry().date()) + ")");
    }
    const std::vector<domain::JournalEntryLine>& lines = entry.lines();
    const std::vector<domain::JournalEntryLine>& originalLines = posted->entry().lines();
    bool mirrors = lines.size() == originalLines.size();
    for (std::size_t i = 0; mirrors && i < lines.size(); ++i) {
        mirrors = lines[i].accountId() == originalLines[i].accountId()
                  && lines[i].amount() == originalLines[i].amount() && lines[i].side() != originalLines[i].side();
    }
    if (!mirrors) {
        throw InvalidReversalException("A reversal of " + originalText
                                       + " must have its lines in the same order, each on the other side");
    }
}

} // namespace

PreparedPosting prepare(const domain::JournalEntry& entry,
                        const domain::ChartOfAccounts& chart,
                        const ledger::Ledger& ledger) {
    return prepare(entry, ledger::PostingMetadata{}, chart, ledger);
}

PreparedPosting prepare(const domain::JournalEntry& entry,
                        const ledger::PostingMetadata& metadata,
                        const domain::ChartOfAccounts& chart,
                        const ledger::Ledger& ledger) {
    // Phase 1: validate. ledger is only read here and in phase 2.
    const std::optional<std::chrono::system_clock::time_point>& recordedAt = metadata.recordedAt;
    const std::optional<std::chrono::system_clock::time_point>& latest = ledger.latestRecordedAt();
    if (recordedAt.has_value() && latest.has_value() && *recordedAt < *latest) {
        throw InvalidRecordedTimeException("A posting recorded at " + domain::formatUtc(*recordedAt)
                                           + " cannot follow one recorded at " + domain::formatUtc(*latest));
    }

    if (entry.currency() != ledger.currency()) {
        throw ledger::LedgerCurrencyMismatchException(
            "JournalEntry currency " + entry.currency().code() + " does not match Ledger currency "
            + ledger.currency().code());
    }

    if (const ledger::AccountingPeriod* closed = ledger.closedPeriodContaining(entry.date())) {
        throw ClosedPeriodPostingException(
            "Cannot post an entry dated " + domain::formatUtc(entry.date()) + " into closed accounting period ["
            + domain::formatUtc(closed->period().start()) + ", " + domain::formatUtc(closed->period().end()) + ")");
    }

    std::vector<const domain::Account*> resolvedAccounts;
    resolvedAccounts.reserve(entry.lines().size());
    for (const domain::JournalEntryLine& line : entry.lines()) {
        const domain::Account* account = chart.findById(line.accountId());
        if (account == nullptr) {
            throw AccountNotFoundException(
                "No account found for AccountId " + std::to_string(line.accountId().value())
                + " referenced by a JournalEntryLine");
        }
        if (!account->isLeaf()) {
            throw InvalidPostingTargetException(
                "Cannot post to non-leaf (group) account: " + account->code().value());
        }
        resolvedAccounts.push_back(account);
    }

    if (entry.isClosing()) {
        ensureClosingEntryShape(resolvedAccounts);
        if (ledger.closingEntryCount() >= kMaxClosingEntries) {
            throw ClosingEntryLimitExceededException("A Ledger may hold at most " + std::to_string(kMaxClosingEntries)
                                                     + " closing entries");
        }
    }

    // The request, beyond its entry.
    if (metadata.idempotencyKey.has_value()) {
        if (const ledger::PostedJournalEntry* earlier = ledger.findByIdempotencyKey(*metadata.idempotencyKey)) {
            throw IdempotencyKeyReusedException("Idempotency key '" + metadata.idempotencyKey->value()
                                                + "' was already used by posting #" + std::to_string(earlier->id().value()));
        }
    }
    if (metadata.reverses.has_value()) {
        ensureValidReversal(entry, *metadata.reverses, ledger);
    }

    // Phase 2: compute. Aggregate duplicate AccountId lines into one net
    // delta per account, then compute each affected account's new
    // balance. MoneyOverflowException here rejects the entry before
    // anything is applied.
    std::vector<std::pair<domain::AccountId, domain::Money>> deltas;
    std::unordered_map<std::uint64_t, std::size_t> deltaIndexByAccountId;
    for (std::size_t i = 0; i < entry.lines().size(); ++i) {
        const domain::JournalEntryLine& line = entry.lines()[i];
        const domain::Money effect = domain::signedEffect(resolvedAccounts[i]->type(), line.side(), line.amount());

        auto it = deltaIndexByAccountId.find(line.accountId().value());
        if (it == deltaIndexByAccountId.end()) {
            deltaIndexByAccountId.emplace(line.accountId().value(), deltas.size());
            deltas.emplace_back(line.accountId(), effect);
        } else {
            std::pair<domain::AccountId, domain::Money>& existing = deltas[it->second];
            existing.second = existing.second + effect;
        }
    }

    std::vector<std::pair<domain::AccountId, domain::Money>> newBalances;
    newBalances.reserve(deltas.size());
    for (const auto& [accountId, delta] : deltas) {
        newBalances.emplace_back(accountId, ledger.balance(accountId) + delta);
    }

    if (entry.isClosing()) {
        ensureClosingEntryIsComplete(entry, chart, ledger, deltas);
    }

    // Phase 3 is commit(), which applies exactly this result.
    return PreparedPosting(entry, std::move(newBalances), metadata, chart, ledger);
}

ledger::PostingId commit(PreparedPosting&& prepared,
                         const domain::ChartOfAccounts& chart,
                         ledger::Ledger& ledger) {
    if (prepared.chart_ == nullptr || prepared.ledger_ == nullptr) {
        throw StalePreparedPostingException("This prepared posting was already committed or moved from");
    }
    if (prepared.chart_ != &chart || prepared.ledger_ != &ledger) {
        throw StalePreparedPostingException("This prepared posting was prepared for a different chart or ledger");
    }
    if (prepared.chartRevision_ != chart.revision() || prepared.ledgerRevision_ != ledger.revision()) {
        throw StalePreparedPostingException(
            "The chart or ledger changed after this posting was prepared; prepare it again");
    }

    // Everything fallible has already succeeded in prepare(). Ledger::commit
    // moves from prepared only once it can no longer fail, so on
    // std::bad_alloc prepared is still whole and this call can be retried.
    const ledger::PostingId id =
        ledger.commit(std::move(prepared.entry_), std::move(prepared.newBalances_), std::move(prepared.metadata_));
    prepared.chart_ = nullptr;
    prepared.ledger_ = nullptr;
    return id;
}

ledger::PostingId post(const domain::JournalEntry& entry,
                        const domain::ChartOfAccounts& chart,
                        ledger::Ledger& ledger) {
    return commit(prepare(entry, chart, ledger), chart, ledger);
}

ledger::PostingId post(const domain::JournalEntry& entry,
                        const ledger::PostingMetadata& metadata,
                        const domain::ChartOfAccounts& chart,
                        ledger::Ledger& ledger) {
    return commit(prepare(entry, metadata, chart, ledger), chart, ledger);
}

std::optional<ledger::PostingId> findReplay(const domain::JournalEntry& entry,
                                            const ledger::PostingMetadata& metadata,
                                            const ledger::Ledger& ledger) {
    if (!metadata.idempotencyKey.has_value()) {
        return std::nullopt;
    }
    const ledger::PostedJournalEntry* earlier = ledger.findByIdempotencyKey(*metadata.idempotencyKey);
    if (earlier == nullptr) {
        return std::nullopt;
    }
    if (earlier->entry() != entry || earlier->reverses() != metadata.reverses) {
        throw IdempotencyKeyReusedException("Idempotency key '" + metadata.idempotencyKey->value()
                                            + "' was already used by posting #" + std::to_string(earlier->id().value())
                                            + " for a different request");
    }
    return earlier->id();
}

PostingOutcome submit(const domain::JournalEntry& entry,
                      const ledger::PostingMetadata& metadata,
                      const domain::ChartOfAccounts& chart,
                      ledger::Ledger& ledger) {
    if (const std::optional<ledger::PostingId> earlier = findReplay(entry, metadata, ledger)) {
        return PostingOutcome{*earlier, /*replayed=*/true};
    }
    return PostingOutcome{post(entry, metadata, chart, ledger), /*replayed=*/false};
}

domain::JournalEntry reversalOf(const ledger::Ledger& ledger,
                                ledger::PostingId original,
                                std::chrono::system_clock::time_point date,
                                std::string description) {
    const ledger::PostedJournalEntry* posted = ledger.findPosting(original);
    if (posted == nullptr) {
        throw UnknownPostingException("No posting #" + std::to_string(original.value()) + " to reverse");
    }
    std::vector<domain::JournalEntryLine> lines;
    lines.reserve(posted->entry().lines().size());
    for (const domain::JournalEntryLine& line : posted->entry().lines()) {
        lines.push_back(line.isDebit() ? domain::JournalEntryLine::credit(line.accountId(), line.amount())
                                       : domain::JournalEntryLine::debit(line.accountId(), line.amount()));
    }
    return domain::JournalEntry::create(date, std::move(description), std::move(lines));
}

void checkCanAddChildAccount(const domain::ChartOfAccounts& chart,
                             const ledger::Ledger& ledger,
                             const domain::Account& parent,
                             const domain::AccountCode& code,
                             const std::string& name) {
    // Only consult ledger for an Account that genuinely belongs to chart:
    // a foreign parent's AccountId is meaningless against this ledger, and
    // must still be rejected by chart's own ForeignAccountException.
    const bool belongsToChart = chart.findById(parent.id()) == &parent;
    if (belongsToChart && ledger.hasPostingHistory(parent.id())) {
        throw PostedAccountCannotBecomeGroupException(
            "Cannot add a child to account " + parent.code().value()
            + ": it has posting history, and a group account cannot be a posting target");
    }
    chart.checkCanAddChildAccount(parent, code, name);
}

domain::Account& addChildAccount(domain::ChartOfAccounts& chart,
                                 const ledger::Ledger& ledger,
                                 domain::Account& parent,
                                 domain::AccountCode code,
                                 std::string name) {
    checkCanAddChildAccount(chart, ledger, parent, code, name);
    return chart.addChildAccount(parent, std::move(code), std::move(name));
}

} // namespace ledgercore::posting

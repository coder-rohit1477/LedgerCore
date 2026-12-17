#pragma once

#include <string>

#include "ledgercore/domain/DomainExceptions.h"

namespace ledgercore::posting {

// Thrown when a JournalEntryLine references an AccountId that does not
// exist in the target ChartOfAccounts. Ledger has no knowledge of
// ChartOfAccounts, so this can only be detected -- and thrown -- here.
class AccountNotFoundException : public ledgercore::LedgerException {
public:
    explicit AccountNotFoundException(const std::string& message) : LedgerException(message) {}
};

// Thrown when a JournalEntryLine targets a non-leaf (group) account.
// Group accounts are aggregation nodes only; only Account::isLeaf()
// accounts may receive postings.
class InvalidPostingTargetException : public ledgercore::LedgerException {
public:
    explicit InvalidPostingTargetException(const std::string& message) : LedgerException(message) {}
};

// Thrown by post() for a JournalEntryKind::Closing entry that is not
// exactly a complete closing entry (see post() for the precise rules):
// wrong account types, a repeated account, more than one Equity
// destination, or a Revenue/Expense balance left non-zero as of the
// entry's closing cutoff. This keeps the Closing marker -- which income
// statements use to exclude an entry from activity -- from ever hiding
// or reshaping ordinary activity.
class InvalidClosingEntryException : public ledgercore::LedgerException {
public:
    explicit InvalidClosingEntryException(const std::string& message) : LedgerException(message) {}
};

// Thrown by post() when the entry's business date lies inside a Closed
// accounting period of the target Ledger ([start, end), see
// Ledger::closeAccountingPeriod). Applies to every entry kind, closing
// entries included; nothing is posted.
class ClosedPeriodPostingException : public ledgercore::LedgerException {
public:
    explicit ClosedPeriodPostingException(const std::string& message) : LedgerException(message) {}
};

// Thrown by post() for a closing entry when the Ledger already holds
// posting::kMaxClosingEntries closing entries.
class ClosingEntryLimitExceededException : public ledgercore::LedgerException {
public:
    explicit ClosingEntryLimitExceededException(const std::string& message) : LedgerException(message) {}
};

// Thrown by posting::commit() when a PreparedPosting cannot be applied as
// prepared: the chart or the Ledger has changed since prepare() (its
// revision() moved on), it was prepared against a different chart or
// Ledger, or it was already committed (or moved from). Nothing is
// changed; call prepare() again against the current state.
class StalePreparedPostingException : public ledgercore::LedgerException {
public:
    explicit StalePreparedPostingException(const std::string& message) : LedgerException(message) {}
};

// Thrown by posting::addChildAccount() when the would-be parent already
// has posting history in the Ledger: giving it a child would turn a
// posted leaf into a group account, which can no longer be a posting
// target -- orphaning its history from Trial Balance and making that
// history impossible to replay.
class PostedAccountCannotBecomeGroupException : public ledgercore::LedgerException {
public:
    explicit PostedAccountCannotBecomeGroupException(const std::string& message) : LedgerException(message) {}
};

// prepare(): the request's idempotency key is already in the ledger; or
// findReplay()/submit(): it is there with a different request.
class IdempotencyKeyReusedException : public ledgercore::LedgerException {
public:
    explicit IdempotencyKeyReusedException(const std::string& message) : LedgerException(message) {}
};

// A PostingId that names no posting in the ledger: a reversal of a
// posting that does not exist.
class UnknownPostingException : public ledgercore::LedgerException {
public:
    explicit UnknownPostingException(const std::string& message) : LedgerException(message) {}
};

// A reversal of a posting that has already been reversed. Reversing it
// again would undo it twice.
class PostingAlreadyReversedException : public ledgercore::LedgerException {
public:
    explicit PostingAlreadyReversedException(const std::string& message) : LedgerException(message) {}
};

// A reversal that is not one: of a closing entry or of another reversal,
// not the exact mirror of its original, or dated before it.
class InvalidReversalException : public ledgercore::LedgerException {
public:
    explicit InvalidReversalException(const std::string& message) : LedgerException(message) {}
};

// A posting recorded at a time earlier than one already in the ledger:
// recorded times never go backwards in posting order (see
// ledger::Ledger::nextRecordedAt()).
class InvalidRecordedTimeException : public ledgercore::LedgerException {
public:
    explicit InvalidRecordedTimeException(const std::string& message) : LedgerException(message) {}
};

} // namespace ledgercore::posting

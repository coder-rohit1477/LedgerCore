#pragma once

#include <string>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingMetadata.h"

namespace ledgercore::persistence::detail {

// One change to a ledger, as a write-ahead log record's payload records
// it: a single record of the snapshot format (SessionStore.h), produced by
// the same code that writes snapshots, so the two cannot drift apart. A
// snapshot stores state rather than history, so it has no record for
// "define a period" or "close a period"; DEFINE-PERIOD and CLOSE-PERIOD
// are the two records only the log uses:
//
//   ACCOUNT ROOT <code> <TYPE> "<name>"
//   ACCOUNT CHILD <parent code> <code> "<name>"
//   ENTRY|CLOSING <date ns> "<description>"   then one line per entry line:
//     DEBIT|CREDIT <code> <minor units>
//   DEFINE-PERIOD <start ns> <end ns>
//   CLOSE-PERIOD <start ns> <end ns>
//   COMPUTED <name> "<formula>"
//
// Each encoder throws PersistenceException if the change cannot be
// represented (an account code containing whitespace or '"', a date
// outside [1900, 2200)), and changes nothing either way. Internal to
// persistence; not installed.

std::string encodeRootAccount(const domain::AccountCode& code, const std::string& name, domain::AccountType type);
std::string encodeChildAccount(const domain::AccountCode& parentCode, const domain::AccountCode& code,
                               const std::string& name);
// Account codes are looked up in chart, which must contain every account
// entry's lines refer to. metadata is the posting's idempotency key and
// the posting it reverses, if any.
std::string encodeJournalEntry(const domain::JournalEntry& entry, const ledger::PostingMetadata& metadata,
                               const domain::ChartOfAccounts& chart);
std::string encodeDefinePeriod(const domain::Period& period);
std::string encodeClosePeriod(const domain::Period& period);
std::string encodeComputedDefinition(const formula::ComputedAccountName& name, const std::string& formulaSource);

// Makes the change record describes, through the same operation a live
// change uses (ChartOfAccounts::addRootAccount(), posting::post(),
// Ledger::defineAccountingPeriod(), ...), so a replayed change is exactly
// the change that was made. Throws PersistenceFormatException for a
// record that is not exactly one well-formed change (including anything
// after its last line), or whatever the operation throws if the change
// cannot be made to this state; either way, as each operation guarantees,
// nothing has changed.
void applyChange(const std::string& record, domain::ChartOfAccounts& chart, ledger::Ledger& ledger,
                 computed::ComputedAccountRegistry& computedAccounts);

} // namespace ledgercore::persistence::detail

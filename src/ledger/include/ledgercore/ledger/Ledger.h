#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/ledger/AccountingPeriod.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/PostedJournalEntry.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"

// Forward declaration only -- Ledger does not depend on ChartOfAccounts.
// This name is needed solely to name the parameter type of the single
// function granted write access below (see the friend declaration in
// Ledger).
namespace ledgercore::domain {
class ChartOfAccounts;
} // namespace ledgercore::domain

namespace ledgercore::ledger {
class Ledger;
} // namespace ledgercore::ledger

// Forward declaration of the Posting Engine's commit step, needed so
// Ledger can grant it (and only it) write access below. Declaring it here
// does not make ledger depend on posting: no posting header is included,
// and the ledger library does not link against the posting library.
namespace ledgercore::posting {
class PreparedPosting;
ledgercore::ledger::PostingId commit(PreparedPosting&& prepared,
                                      const ledgercore::domain::ChartOfAccounts& chart,
                                      ledgercore::ledger::Ledger& ledger);
} // namespace ledgercore::posting

namespace ledgercore::ledger {

// Posted-state truth for one Chart of Accounts: a single fixed Currency, a
// cached signed Money balance per AccountId, and an append-only history of
// every JournalEntry actually applied.
//
// Ledger holds no AccountType logic and no reference to ChartOfAccounts --
// both belong to PostingEngine, the only component with both a
// JournalEntry and a specific chart to check it against (see
// posting::post()).
//
// The only way to change a Ledger's balances or history is
// posting::commit() (which posting::post() calls), granted access via the
// friend declaration below --
// mirroring how only ChartOfAccounts may construct or attach an Account.
// This single choke point is what guarantees balances_ and postedEntries_
// can never drift out of sync. The Ledger also owns its accounting
// periods (defineAccountingPeriod / closeAccountingPeriod): metadata that
// post() consults to refuse postings into a closed period, but which can
// never change a balance or a posted entry.
class Ledger {
public:
    explicit Ledger(domain::Currency currency);

    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;

    const domain::Currency& currency() const noexcept { return currency_; }

    // Returns Money::zero(currency()) for an account with no posted
    // activity, so callers never need to distinguish "missing balance"
    // from "zero balance".
    domain::Money balance(domain::AccountId accountId) const;

    // Whether any posted JournalEntry has a line referencing accountId --
    // including an account whose postings net to a zero balance. O(1):
    // answered from the balance map, which holds an entry for exactly the
    // accounts that appear in postedEntries() (see Ledger.cpp).
    bool hasPostingHistory(domain::AccountId accountId) const noexcept;

    // Append-only, in posting order. The vector reference itself stays
    // valid for the Ledger's lifetime, but references, pointers, or
    // iterators to its *elements* are invalidated by the next posting
    // (the vector may reallocate) -- copy what must outlive one.
    const std::vector<PostedJournalEntry>& postedEntries() const noexcept { return postedEntries_; }

    // The posted entry with this PostingId, or nullptr. O(1). The pointer
    // is invalidated like a reference into postedEntries().
    const PostedJournalEntry* findPosting(PostingId id) const noexcept;

    // The posted entry whose request carried key, or nullptr. O(1)
    // average; same pointer lifetime as findPosting().
    const PostedJournalEntry* findByIdempotencyKey(const IdempotencyKey& key) const;

    // The reversal entry posted for original, if it has been reversed
    // (an entry is reversed at most once). O(1) average.
    std::optional<PostingId> reversalOf(PostingId original) const;

    // How many posted entries are JournalEntryKind::Closing. O(1).
    std::size_t closingEntryCount() const noexcept { return closingEntryCount_; }

    // Accounting periods: metadata restricting *which business dates* this
    // Ledger accepts new postings for. They never change a balance or a
    // posted entry, and reports ignore them.
    //
    // defineAccountingPeriod() adds an Open period. Throws
    // AccountingPeriodOverlapException if it overlaps or duplicates an
    // existing period; adjacent periods (one's end == the next's start)
    // and gaps between periods are allowed, and periods may be defined in
    // any order. Strong exception guarantee.
    void defineAccountingPeriod(const domain::Period& period);

    // Open -> Closed for the period with exactly these bounds. From then
    // on posting::post() rejects any entry whose date() lies in
    // [start, end). Throws UnknownAccountingPeriodException if no period
    // has exactly these bounds, AccountingPeriodAlreadyClosedException if
    // it is already closed. There is no reopen.
    void closeAccountingPeriod(const domain::Period& period);

    // Throw exactly what defineAccountingPeriod(period) /
    // closeAccountingPeriod(period) would, and change nothing: once one
    // returns, that call can fail only for lack of memory. For callers
    // that must act between validating a change and making it (e.g.
    // record it in a write-ahead log first). The two operations run these
    // same checks.
    void checkCanDefineAccountingPeriod(const domain::Period& period) const;
    void checkCanCloseAccountingPeriod(const domain::Period& period) const;

    // Every defined period, ordered by ascending start (deterministic).
    const std::vector<AccountingPeriod>& accountingPeriods() const noexcept { return accountingPeriods_; }

    // The Closed period whose [start, end) contains date, or nullptr. The
    // pointer is invalidated by the next defineAccountingPeriod().
    const AccountingPeriod* closedPeriodContaining(std::chrono::system_clock::time_point date) const noexcept;

    // Increases by exactly 1 on every successful change -- a posting, or an
    // accounting period defined or closed -- and never on a failed one.
    // Lets a caller detect, in O(1), that the Ledger changed since it last
    // looked: posting::commit() uses it to refuse a PreparedPosting whose
    // computed balances or period checks may no longer hold.
    std::uint64_t revision() const noexcept { return revision_; }

    // The latest PostingMetadata::recordedAt of any posting, if any has
    // one. posting::prepare() refuses an earlier one, so recorded times
    // never go backwards in posting order.
    const std::optional<std::chrono::system_clock::time_point>& latestRecordedAt() const noexcept {
        return latestRecordedAt_;
    }

    // The time to record for the next posting, given the clock's reading
    // now: now truncated to whole microseconds, but at least 1 us after
    // latestRecordedAt(). So recorded times strictly increase even when
    // the wall clock steps back (an NTP correction) or two postings fall
    // within one microsecond. Microseconds because every platform's
    // system_clock represents them exactly (nanoseconds on Linux,
    // 100 ns on Windows, microseconds on macOS): a recorded time written
    // on one platform must load exactly on another.
    std::chrono::system_clock::time_point nextRecordedAt(std::chrono::system_clock::time_point now) const;

private:
    friend PostingId posting::commit(posting::PreparedPosting&& prepared,
                                     const domain::ChartOfAccounts& chart,
                                     Ledger& ledger);

    // Applies already-computed, already-checked new balances and records
    // exactly one PostedJournalEntry with metadata. By the time this runs,
    // every business-rule check (account existence, posting target,
    // currency match, Money overflow, periods, closing rules, idempotency
    // key unused, reversal rules) has already succeeded in
    // posting::prepare(), so nothing here can fail for a business reason.
    // Against allocation failure it gives the strong guarantee, and its
    // arguments are moved from only once nothing can fail: if this
    // throws, all three are left intact, so the caller can retry.
    PostingId commit(domain::JournalEntry&& entry,
                     std::vector<std::pair<domain::AccountId, domain::Money>>&& newBalances,
                     PostingMetadata&& metadata);

    domain::Currency currency_;
    std::unordered_map<std::uint64_t, domain::Money> balances_;
    std::vector<PostedJournalEntry> postedEntries_;
    std::unordered_map<std::string, PostingId> postingsByIdempotencyKey_;
    std::unordered_map<std::uint64_t, PostingId> reversalsByOriginal_;
    std::vector<AccountingPeriod> accountingPeriods_;
    std::uint64_t nextPostingId_ = 1;
    std::size_t closingEntryCount_ = 0;
    std::uint64_t revision_ = 0;
    std::optional<std::chrono::system_clock::time_point> latestRecordedAt_;
};

} // namespace ledgercore::ledger

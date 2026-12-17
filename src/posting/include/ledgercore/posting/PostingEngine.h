#pragma once

#include <cstddef>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostedJournalEntry.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"

namespace ledgercore::posting {

// The most closing entries (JournalEntryKind::Closing) one Ledger accepts --
// monthly closes for 83 years. Validating a closing entry replays the
// Ledger's history, so without a bound a snapshot made of many small valid
// closing entries would cost O(closings x history) to load; with it, the
// worst case is at most this many history scans. prepare() rejects the next
// closing entry once the Ledger holds this many
// (ClosingEntryLimitExceededException), live or during load.
inline constexpr std::size_t kMaxClosingEntries = 1000;

// A JournalEntry that prepare() has fully validated against one chart and
// Ledger, with every affected account's new balance already computed:
// everything commit() needs to apply it without any check that can fail
// for a business reason.
//
// It is tied to the exact state it was validated against. commit() applies
// it only to the same chart and Ledger, and only if neither has changed
// since (by revision()); otherwise StalePreparedPostingException. That
// matters because a change in between can invalidate the validation: a
// target leaf that gains a child is now a group, a newly closed period may
// contain the entry's date, and any other posting changes the balances
// computed here.
//
// Move-only and single-use: committing it, or moving from it, leaves it
// unable to commit again. It refers to its chart and Ledger only by
// identity, so it never reads either after they are destroyed.
class PreparedPosting {
public:
    PreparedPosting(const PreparedPosting&) = delete;
    PreparedPosting& operator=(const PreparedPosting&) = delete;
    PreparedPosting& operator=(PreparedPosting&&) = delete;

    PreparedPosting(PreparedPosting&& other) noexcept
        : entry_(std::move(other.entry_)),
          newBalances_(std::move(other.newBalances_)),
          metadata_(std::move(other.metadata_)),
          chart_(std::exchange(other.chart_, nullptr)),
          chartRevision_(other.chartRevision_),
          ledger_(std::exchange(other.ledger_, nullptr)),
          ledgerRevision_(other.ledgerRevision_) {}

    ~PreparedPosting() = default;

    // The validated entry that commit() will post: what a write-ahead log
    // records before committing. Unspecified once committed or moved from.
    const domain::JournalEntry& entry() const noexcept { return entry_; }

    // The metadata commit() will record with it (likewise unspecified once
    // committed or moved from).
    const ledger::PostingMetadata& metadata() const noexcept { return metadata_; }

private:
    friend PreparedPosting prepare(const domain::JournalEntry& entry,
                                   const ledger::PostingMetadata& metadata,
                                   const domain::ChartOfAccounts& chart,
                                   const ledger::Ledger& ledger);
    friend ledger::PostingId commit(PreparedPosting&& prepared,
                                    const domain::ChartOfAccounts& chart,
                                    ledger::Ledger& ledger);

    PreparedPosting(domain::JournalEntry entry,
                    std::vector<std::pair<domain::AccountId, domain::Money>> newBalances,
                    ledger::PostingMetadata metadata,
                    const domain::ChartOfAccounts& chart,
                    const ledger::Ledger& ledger)
        : entry_(std::move(entry)),
          newBalances_(std::move(newBalances)),
          metadata_(std::move(metadata)),
          chart_(&chart),
          chartRevision_(chart.revision()),
          ledger_(&ledger),
          ledgerRevision_(ledger.revision()) {}

    domain::JournalEntry entry_;
    std::vector<std::pair<domain::AccountId, domain::Money>> newBalances_;
    ledger::PostingMetadata metadata_;
    // Compared by address only, never dereferenced; nullptr once committed
    // or moved from.
    const domain::ChartOfAccounts* chart_;
    std::uint64_t chartRevision_;
    const ledger::Ledger* ledger_;
    std::uint64_t ledgerRevision_;
};

// The Posting Engine: the only component aware of both JournalEntry and
// ChartOfAccounts. Applies a validated, balanced JournalEntry to a
// specific ChartOfAccounts, recording the effect in a Ledger, in two
// steps that callers may also run separately:
//
//   prepare()  every check that can reject the entry; changes nothing
//   commit()   applies a PreparedPosting; cannot fail for a business reason
//
// Between them a caller can do work that must happen only for an entry
// that will certainly post, and before it is visible -- such as appending
// it to a write-ahead log. post() is prepare() then commit().
//
// Neither step mutates entry, any Account, or chart -- the only thing
// commit() mutates is ledger, and only through Ledger's controlled commit
// path.
//
// prepare(), in sequence: validate (entry currency matches ledger
// currency; entry date is not inside a Closed accounting period of
// ledger, else ClosedPeriodPostingException; every line's account exists
// and is a leaf), then compute every affected account's new balance
// (aggregating duplicate AccountId lines first, via domain::signedEffect())
// -- so a Money overflow is also caught before anything is applied, and a
// JournalEntry is never partially posted.
//
// A JournalEntryKind::Closing entry is excluded from income statements, so
// it is additionally validated, before any mutation, to be exactly a
// complete closing entry; otherwise InvalidClosingEntryException:
//   - every line targets a Revenue, Expense, or Equity account, and at
//     least one targets a Revenue/Expense account;
//   - no account appears on more than one line;
//   - at most one line targets an Equity account (the retained-earnings
//     destination; none only when revenue and expenses offset exactly);
//   - with the entry applied, every Revenue/Expense account in chart has a
//     zero balance counting all posted entries dated before
//     entry.closingCutoff().
// A closing entry is also rejected (ClosingEntryLimitExceededException) if
// ledger already holds kMaxClosingEntries closing entries -- checked before
// the history replay the completeness rule needs.
// These leave no freedom beyond the choice of Equity account, so a
// Closing entry -- posted live or replayed from a snapshot -- is always
// one closing::closeTemporaryAccounts() could have produced.
//
// prepare() throws exactly the exceptions documented above, changing
// nothing; the returned PreparedPosting holds its own copy of entry.
PreparedPosting prepare(const domain::JournalEntry& entry,
                        const domain::ChartOfAccounts& chart,
                        const ledger::Ledger& ledger);

// prepare() for a posting request with metadata (see PostingMetadata),
// which commit() then records with the entry. Additionally, before
// computing anything:
//
//   idempotencyKey  must not already be in ledger, whatever entry it came
//                   with: else IdempotencyKeyReusedException. (submit()
//                   turns a retry of the same request into a replay
//                   instead.)
//   reverses        the request is a reversal of that posting, so:
//                   - it must exist (UnknownPostingException);
//                   - it must not already be reversed
//                     (PostingAlreadyReversedException);
//                   - it must be neither a closing entry nor itself a
//                     reversal, and entry must be its exact mirror -- a
//                     Standard entry with the same lines in the same
//                     order, each on the other side -- dated no earlier
//                     than it (InvalidReversalException).
//                   The description is free. So the reverses link can
//                   never hide an arbitrary entry: a posting and its
//                   reversal always net to zero on every account.
//   recordedAt      must not be earlier than ledger.latestRecordedAt()
//                   (InvalidRecordedTimeException), so recorded times
//                   never go backwards -- not even in a hand-edited
//                   snapshot or log. prepare() never reads a clock: it
//                   records what it is given (see PostingMetadata).
//
// These rules hold wherever an entry is posted -- live, or replayed from
// a snapshot or a write-ahead log.
PreparedPosting prepare(const domain::JournalEntry& entry,
                        const ledger::PostingMetadata& metadata,
                        const domain::ChartOfAccounts& chart,
                        const ledger::Ledger& ledger);

// Applies prepared to ledger and returns its PostingId. Throws
// StalePreparedPostingException, changing nothing, if prepared was made
// for a different chart or Ledger, either has changed since (revision()),
// or prepared was already committed or moved from. Otherwise the only
// possible failure is std::bad_alloc, with the strong guarantee: ledger is
// unchanged and prepared is left intact, so the same commit can be retried.
ledger::PostingId commit(PreparedPosting&& prepared,
                         const domain::ChartOfAccounts& chart,
                         ledger::Ledger& ledger);

// commit(prepare(entry, chart, ledger), chart, ledger).
ledger::PostingId post(const domain::JournalEntry& entry,
                        const domain::ChartOfAccounts& chart,
                        ledger::Ledger& ledger);

// commit(prepare(entry, metadata, chart, ledger), chart, ledger). Strict:
// a used idempotency key is an error here, as it is when replaying a
// snapshot. A client retrying a request wants submit().
ledger::PostingId post(const domain::JournalEntry& entry,
                        const ledger::PostingMetadata& metadata,
                        const domain::ChartOfAccounts& chart,
                        ledger::Ledger& ledger);

// What submit() did with a request.
struct PostingOutcome {
    ledger::PostingId id;
    // true: the request's idempotency key was already in the ledger, for
    // this same request, and id is that earlier posting; nothing changed.
    bool replayed = false;
};

// Whether a request is a retry of one ledger already posted. Returns
// std::nullopt if metadata has no idempotency key, or the key is not in
// ledger; the earlier posting's PostingId if the key is there with the
// same request -- the same entry (operator==) and the same reverses.
// Throws IdempotencyKeyReusedException if the key is there with a
// different request: a client bug, or two clients sharing keys, that
// returning the earlier result would hide. Changes nothing.
std::optional<ledger::PostingId> findReplay(const domain::JournalEntry& entry,
                                            const ledger::PostingMetadata& metadata,
                                            const ledger::Ledger& ledger);

// Posts a request a client may send more than once -- after a timeout, a
// lost reply, or a crash -- so that it posts at most once: findReplay(),
// and if it finds the earlier posting, returns it with replayed = true
// and changes nothing; otherwise post(entry, metadata, chart, ledger).
PostingOutcome submit(const domain::JournalEntry& entry,
                      const ledger::PostingMetadata& metadata,
                      const domain::ChartOfAccounts& chart,
                      ledger::Ledger& ledger);

// The entry that reverses the posting original: its lines in the same
// order, each on the other side, dated date and described description.
// Post it with metadata.reverses = original, which prepare() checks
// (this function does not: it only builds the entry). Throws
// UnknownPostingException if ledger has no posting original, and
// whatever JournalEntry::create() throws for description.
domain::JournalEntry reversalOf(const ledger::Ledger& ledger,
                                ledger::PostingId original,
                                std::chrono::system_clock::time_point date,
                                std::string description);

// The only public way to add a child account (ChartOfAccounts's own
// child-attach operation is private, with this function as its sole
// friend). Only leaf accounts may be posting targets, and attaching a
// child turns its parent into a group --
// but ChartOfAccounts deliberately knows nothing about Ledger, so it
// cannot tell whether that parent was already posted to. This is the one
// place with both, mirroring post(): if parent has any posting history
// in ledger (even history that nets to a zero balance), throws
// PostedAccountCannotBecomeGroupException before touching chart;
// otherwise forwards to the chart's private operation unchanged, so every
// chart-level rule (foreign parent, duplicate code, empty name) is still
// enforced there, with chart and ledger both left unchanged on any
// failure.
// Throws exactly what addChildAccount(chart, ledger, parent, code, name)
// would, and changes nothing (see
// ChartOfAccounts::checkCanAddRootAccount()). addChildAccount() runs this
// same check.
void checkCanAddChildAccount(const domain::ChartOfAccounts& chart,
                             const ledger::Ledger& ledger,
                             const domain::Account& parent,
                             const domain::AccountCode& code,
                             const std::string& name);

domain::Account& addChildAccount(domain::ChartOfAccounts& chart,
                                 const ledger::Ledger& ledger,
                                 domain::Account& parent,
                                 domain::AccountCode code,
                                 std::string name);

} // namespace ledgercore::posting

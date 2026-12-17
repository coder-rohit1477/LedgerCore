#pragma once

#include <chrono>
#include <optional>

#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/PostingId.h"

namespace ledgercore::ledger {

// What a posting records besides its JournalEntry: facts about the posting
// request, which therefore belong to the Ledger rather than to the domain
// JournalEntry (which knows nothing of PostingIds or retries). Kept with
// the PostedJournalEntry, saved in snapshots, and logged in data
// directories.
struct PostingMetadata {
    // The request's idempotency key, if it has one. Unique within a
    // Ledger, permanently: a key is never released for reuse.
    std::optional<IdempotencyKey> idempotencyKey;

    // For a reversal entry, the posting it reverses (see
    // posting::reversalOf()).
    std::optional<PostingId> reverses;
    // When the ledger recorded the posting: transaction time, as opposed
    // to the entry's business date (JournalEntry::date()), which the
    // client chooses and may lie in the past. Audits need both -- "when
    // was this booked?" exposes an entry backdated into a closed month.
    //
    // The posting engine records exactly what it is given and never
    // reads a clock, so a replay reproduces the original value. The front
    // ends that make new postings stamp it from a clock
    // (Ledger::nextRecordedAt()); std::nullopt means unknown -- a posting
    // made by a caller that did not stamp it, or saved before LedgerCore
    // recorded the time (snapshot format v4 and earlier). Never invented.
    //
    // Not part of the request: a retry (posting::findReplay()) matches on
    // the entry and reverses only, and is answered with the original
    // posting, original time included.
    std::optional<std::chrono::system_clock::time_point> recordedAt;
};

} // namespace ledgercore::ledger

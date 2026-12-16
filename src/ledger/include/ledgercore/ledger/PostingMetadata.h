#pragma once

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
};

} // namespace ledgercore::ledger

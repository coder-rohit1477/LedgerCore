#pragma once

#include <chrono>
#include <utility>

#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"

namespace ledgercore::ledger {

class Ledger;

// The fact that a validated JournalEntry was actually applied to a Ledger:
// a Ledger-assigned PostingId, a copy of the JournalEntry that was posted,
// and the time the Ledger recorded it (distinct from the entry's own
// business date()).
//
// This is the "proposed vs. posted" distinction: JournalEntry is a
// balanced, validated, but not-yet-applied value; PostedJournalEntry is
// the record that it was applied, with identity and a timestamp that
// JournalEntry itself deliberately does not carry.
//
// Only Ledger constructs a PostedJournalEntry, since only Ledger assigns
// PostingId and knows the moment of posting -- mirrors how only
// ChartOfAccounts constructs an Account.
class PostedJournalEntry {
public:
    PostingId id() const noexcept { return id_; }
    const domain::JournalEntry& entry() const noexcept { return entry_; }
    std::chrono::system_clock::time_point postedAt() const noexcept { return postedAt_; }

    // The idempotency key the posting request carried, if any.
    const std::optional<IdempotencyKey>& idempotencyKey() const noexcept { return metadata_.idempotencyKey; }

    // For a reversal entry, the posting it reverses.
    std::optional<PostingId> reverses() const noexcept { return metadata_.reverses; }

    const PostingMetadata& metadata() const noexcept { return metadata_; }

private:
    friend class Ledger;

    PostedJournalEntry(PostingId id, domain::JournalEntry entry, std::chrono::system_clock::time_point postedAt,
                       PostingMetadata metadata)
        : id_(id), entry_(std::move(entry)), postedAt_(postedAt), metadata_(std::move(metadata)) {}

    PostingId id_;
    domain::JournalEntry entry_;
    std::chrono::system_clock::time_point postedAt_;
    PostingMetadata metadata_;
};

} // namespace ledgercore::ledger

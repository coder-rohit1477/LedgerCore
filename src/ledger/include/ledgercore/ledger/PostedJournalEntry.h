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

    // When the ledger recorded this posting, if known (see
    // PostingMetadata::recordedAt): durable, so the same across a save and
    // load, a restart, or a crash.
    const std::optional<std::chrono::system_clock::time_point>& recordedAt() const noexcept {
        return metadata_.recordedAt;
    }

    // The time this PostedJournalEntry object was created in the current
    // process: never saved, so after a load or a restart it is the time of
    // the replay, not of the posting. Kept only for compatibility.
    [[deprecated("not durable: it changes across a load or a restart; use recordedAt()")]]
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

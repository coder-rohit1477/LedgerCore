#pragma once

#include <cstdint>

namespace ledgercore::ledger {

// Stable identity for one posted transaction within a single Ledger.
// Ledger-assigned and monotonically increasing; only Ledger constructs
// values of this type (see Ledger::commit()).
//
// JournalEntry deliberately has no ID of its own: identity belongs to the
// fact that an entry was posted to a particular Ledger, not to the entry
// value itself, which can be constructed, copied, and discarded freely.
class PostingId {
public:
    explicit PostingId(std::uint64_t value) noexcept : value_(value) {}

    std::uint64_t value() const noexcept { return value_; }

    friend bool operator==(const PostingId& lhs, const PostingId& rhs) noexcept {
        return lhs.value_ == rhs.value_;
    }

    friend bool operator!=(const PostingId& lhs, const PostingId& rhs) noexcept {
        return !(lhs == rhs);
    }

private:
    std::uint64_t value_;
};

} // namespace ledgercore::ledger

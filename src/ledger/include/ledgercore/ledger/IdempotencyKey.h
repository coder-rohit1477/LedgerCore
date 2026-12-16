#pragma once

#include <cstddef>
#include <string>
#include <utility>

#include "ledgercore/ledger/LedgerExceptions.h"

namespace ledgercore::ledger {

// A client-chosen identifier for one posting request, so that retrying the
// request -- after a timeout, a crash, or a lost reply -- cannot post it
// twice (see posting::post(entry, chart, ledger, metadata)).
//
// 1 to kMaxLength characters from A-Z a-z 0-9 '-' '_' '.' ':', which fits
// UUIDs and the usual "<source>:<id>" references, and needs no quoting or
// escaping on a command line, in a write-ahead log, or in a snapshot.
// Validated on construction and immutable, so any IdempotencyKey that
// exists is valid.
class IdempotencyKey {
public:
    static constexpr std::size_t kMaxLength = 128;

    explicit IdempotencyKey(std::string value) : value_(std::move(value)) {
        if (value_.empty() || value_.size() > kMaxLength) {
            throw InvalidIdempotencyKeyException("An idempotency key must be 1 to " + std::to_string(kMaxLength)
                                                 + " characters long");
        }
        for (const char c : value_) {
            if (!isAllowed(c)) {
                throw InvalidIdempotencyKeyException(
                    "An idempotency key may contain only letters, digits, and - _ . : (got '" + value_ + "')");
            }
        }
    }

    const std::string& value() const noexcept { return value_; }

    friend bool operator==(const IdempotencyKey& lhs, const IdempotencyKey& rhs) noexcept {
        return lhs.value_ == rhs.value_;
    }

    friend bool operator!=(const IdempotencyKey& lhs, const IdempotencyKey& rhs) noexcept {
        return !(lhs == rhs);
    }

private:
    // Explicit ranges, not <cctype>, so the rule does not depend on the
    // locale.
    static bool isAllowed(char c) noexcept {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'
               || c == '.' || c == ':';
    }

    std::string value_;
};

} // namespace ledgercore::ledger

#pragma once

#include <cstdint>

namespace ledgercore::domain {

// Stable, system-assigned identity for an Account, distinct from
// AccountCode. Only ChartOfAccounts generates values of this type.
//
// This exists separately from AccountCode so that journal lines and
// ledger balances reference an account by an identity that is not a
// business code: if they referenced AccountCode directly, renumbering
// "1110" to "1115" would silently orphan history. (Snapshots persist
// AccountCode instead, and AccountIds are regenerated on load.)
class AccountId {
public:
    explicit AccountId(std::uint64_t value) noexcept : value_(value) {}

    std::uint64_t value() const noexcept { return value_; }

    friend bool operator==(const AccountId& lhs, const AccountId& rhs) noexcept {
        return lhs.value_ == rhs.value_;
    }

    friend bool operator!=(const AccountId& lhs, const AccountId& rhs) noexcept {
        return !(lhs == rhs);
    }

private:
    std::uint64_t value_;
};

} // namespace ledgercore::domain

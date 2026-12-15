#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/AccountType.h"

namespace ledgercore::domain {

// A node in the Chart of Accounts tree.
//
// Account is immutable after construction: identity, code, name, type,
// and parent linkage never change, and there are no setters. Only
// ChartOfAccounts may construct an Account or attach a child to one (see
// the `friend` declaration below); this is what lets ChartOfAccounts
// enforce invariants -- unique codes, a single parent, AccountType
// inheritance -- at one choke point instead of trusting every call site.
//
// Design decision: a child Account always inherits its
// parent's AccountType. addChild() takes no AccountType parameter, so a
// mismatched type is not just rejected -- it cannot be expressed. This
// guarantees every branch of the tree represents exactly one accounting
// category from root to leaf.
//
// Account holds no balance and no posting logic: balances belong to
// ledger::Ledger and posting rules to posting::post().
class Account {
public:
    // Account has identity and lives only inside its ChartOfAccounts
    // (owned via unique_ptr, never by value). Copying or moving one out of
    // -- or over -- a chart-owned instance would leave the chart's code/id
    // indexes and children's parent pointers referring to a different or
    // emptied object, so all four are deleted rather than left implicit.
    Account(const Account&) = delete;
    Account& operator=(const Account&) = delete;
    Account(Account&&) = delete;
    Account& operator=(Account&&) = delete;

    AccountId id() const noexcept { return id_; }
    const AccountCode& code() const noexcept { return code_; }
    const std::string& name() const noexcept { return name_; }
    AccountType type() const noexcept { return type_; }

    const Account* parent() const noexcept { return parent_; }
    bool isRoot() const noexcept { return parent_ == nullptr; }
    bool isLeaf() const noexcept { return children_.empty(); }

    std::vector<const Account*> children() const;

private:
    friend class ChartOfAccounts;

    Account(AccountId id, AccountCode code, std::string name, AccountType type, Account* parent);

    // Throws InvalidAccountException for a name an Account cannot have.
    static void ensureValidName(const std::string& name);

    // Constructs a child owned by this Account, inheriting this
    // Account's type. Returns a non-owning pointer to the new child.
    Account* addChild(AccountId id, AccountCode code, std::string name);

    AccountId id_;
    AccountCode code_;
    std::string name_;
    AccountType type_;
    Account* parent_;
    std::vector<std::unique_ptr<Account>> children_;
    // 1 for a root account, parent's depth + 1 otherwise; fixed at
    // construction. Lets ChartOfAccounts enforce its maximum depth in O(1).
    std::size_t depth_;
};

} // namespace ledgercore::domain

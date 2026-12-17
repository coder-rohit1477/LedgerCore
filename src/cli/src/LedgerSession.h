#pragma once

#include <memory>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/persistence/SessionStore.h"

namespace ledgercore::cli {

// Owns the three pieces of state one CLI run (a REPL session or a script
// run) shares across every command: a ChartOfAccounts, a Ledger fixed to
// one Currency, and a ComputedAccountRegistry. By default all three are
// in memory only -- nothing here talks to a file unless replaceState()
// is called with an already-loaded candidate (see below); state is lost
// when the process exits unless the 'save' command was used first. A
// durable session (--data-dir) instead keeps them in a
// persistence::DataDirectory, which makes every change durable as it is
// made.
//
// This is the one facade the CLI needs: something has to own these three
// objects for the process's lifetime so commands can share them, and
// non-copyable, non-movable ChartOfAccounts/Ledger/ComputedAccountRegistry
// each already require exactly this kind of single owner. It is not a
// generic application-service layer -- it has no behavior of its own
// beyond owning these three objects, exposing them read-only, routing
// each change to the in-memory objects or the data directory, and
// atomically swapping all three at once for 'load'.
//
// Each object is held through a unique_ptr specifically so that swap is
// possible at all: ChartOfAccounts/Ledger/ComputedAccountRegistry remain
// exactly as non-movable as they have always been (that is not changed,
// here or anywhere else) -- but a unique_ptr *handle* to one is itself
// movable, so replaceState() can hand over an entirely new set of three
// freshly-built objects via three plain pointer moves, none of which can
// fail partway.
class LedgerSession {
public:
    // An in-memory session: nothing is written anywhere unless 'save' is
    // used.
    explicit LedgerSession(domain::Currency currency);

    // A durable session (--data-dir): every change goes through
    // directory, which logs it before making it (see
    // persistence::DataDirectory), and owns the state.
    explicit LedgerSession(std::unique_ptr<persistence::DataDirectory> directory);

    ~LedgerSession();
    LedgerSession(const LedgerSession&) = delete;
    LedgerSession& operator=(const LedgerSession&) = delete;

    // Read-only: every change goes through the operations below, so a
    // durable session cannot be changed without logging the change.
    const domain::ChartOfAccounts& chart() const noexcept;
    const ledger::Ledger& ledger() const noexcept;
    const computed::ComputedAccountRegistry& computedAccounts() const noexcept;

    // Always the *current* Ledger's own currency -- not a separately
    // cached copy -- so it stays correct across a replaceState() that
    // swaps in a Ledger fixed to a different currency than the one this
    // session started with.
    const domain::Currency& currency() const noexcept { return ledger().currency(); }

    // The changes a command can make, each exactly the domain operation
    // it names (ChartOfAccounts::addRootAccount(),
    // posting::addChildAccount(), posting::post(), ...) -- in a durable
    // session, made through the data directory instead.
    const domain::Account& addRootAccount(domain::AccountCode code, std::string name, domain::AccountType type);
    const domain::Account& addChildAccount(const domain::Account& parent, domain::AccountCode code, std::string name);
    ledger::PostingId post(const domain::JournalEntry& entry);
    // posting::submit(): a posting request that may be a retry (see
    // persistence::DataDirectory::submit() for a durable session).
    posting::PostingOutcome submit(const domain::JournalEntry& entry, const ledger::PostingMetadata& metadata);
    void defineAccountingPeriod(const domain::Period& period);
    void closeAccountingPeriod(const domain::Period& period);
    void defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource);

    // The data directory of a durable session; nullptr in memory.
    persistence::DataDirectory* dataDirectory() noexcept { return directory_.get(); }
    const persistence::DataDirectory* dataDirectory() const noexcept { return directory_.get(); }

    // Atomically replaces an in-memory session's entire state with an
    // already-fully-reconstructed candidate from persistence::load().
    // Every fallible step (parsing the snapshot, replaying it through
    // posting::post()) has already happened by the time a
    // persistence::LoadedSession exists at all -- persistence::load()
    // either throws (and this is never called) or returns a complete
    // candidate. The three moves below are unconditionally noexcept, so
    // once this is called it cannot leave the session partially
    // replaced: callers must call persistence::load() first and only
    // pass its result here after it has already succeeded. Throws
    // std::logic_error, changing nothing, for a durable session, whose
    // state only its data directory may change.
    void replaceState(persistence::LoadedSession loaded);

private:
    // metadata, recorded at the next time from the system clock.
    ledger::PostingMetadata recordedNow(ledger::PostingMetadata metadata) const;

    std::unique_ptr<domain::ChartOfAccounts> chart_;
    std::unique_ptr<ledger::Ledger> ledger_;
    std::unique_ptr<computed::ComputedAccountRegistry> computedAccounts_;
    std::unique_ptr<persistence::DataDirectory> directory_;  // set only for a durable session
};

} // namespace ledgercore::cli

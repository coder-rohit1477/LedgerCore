#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/persistence/SessionStore.h"

namespace ledgercore::persistence {

namespace detail {
class LockedFile;
class WriteAheadLog;
} // namespace detail

// A ledger kept in a directory, where every change is durable once the
// call making it returns: a snapshot of the ledger as of some change, plus
// a write-ahead log of every change since.
//
// Each change is checked (throwing exactly what the change itself would),
// encoded, appended to the log, synced to stable storage, and only then
// made to the ledger in memory. A change that is rejected is never
// logged; a change that returns has been logged durably; and opening the
// directory again -- after an exit, a crash, or a power loss -- replays
// the log over the snapshot and recovers exactly the changes that
// returned. (A change whose call threw because writing the log failed has
// an unknown outcome, as with any database: it may or may not be
// recovered.)
//
// The directory holds, by change sequence number N (zero-padded to 20
// digits, so names sort in order):
//   snapshot-N   the ledger after changes 1..N (SessionStore's format)
//   wal-(N+1)    the log of changes N+1, N+2, ... (one file, append-only)
//   LOCK         held exclusively while the directory is open
// checkpoint() writes snapshot-M for the current change M, starts an
// empty wal-(M+1), and removes the files it supersedes. Every step of a
// checkpoint is safe to interrupt: opening uses the newest snapshot and
// its log, creates the log if a checkpoint stopped before creating it,
// and removes superseded files.
//
// The ledger is owned here and exposed read-only, so it cannot change
// except through this class's own operations. One process at a time: a
// second open of the same directory throws until the first is closed.
//
// After a failure that leaves the log in an unknown state (a failed write
// or sync -- never retried; see WriteAheadLog), or a failure to make a
// change already logged (only possible for lack of memory), the directory
// refuses every further change and checkpoint: reopening it recovers
// whatever the log durably holds. Reading the ledger stays possible.
//
// Threads: changes (and checkpoint()) must come from one thread at a
// time -- the caller serializes them. Any number of other threads may
// read chart(), ledger() and computedAccounts() concurrently with a
// change, provided they hold lockForReading() for as long as they use
// them. A change holds the matching exclusive lock only while it is made
// in memory -- after its record is durable -- so readers never wait for a
// sync, and never see a change that a crash could take back.
//
// Changes the snapshot format cannot represent -- dates outside
// [1900-01-01, 2200-01-01), account codes or computed-account names
// containing whitespace or '"' -- are refused with PersistenceException
// before anything is logged; an in-memory ledger would accept them and
// fail only when saved.
class DataDirectory {
public:
    // Where a data directory reads the time it records with each posting
    // (PostingMetadata::recordedAt). Injectable so tests can step it --
    // including backwards.
    using Clock = std::function<std::chrono::system_clock::time_point()>;

    // Opens directory, recovering the ledger from its newest snapshot and
    // log. A directory that does not exist, or is empty, is created and
    // initialized with an empty ledger in currencyIfNew (ignored for an
    // existing ledger). Throws PersistenceException if directory holds
    // anything else (it is not a data directory), if another process has
    // it open, or if it cannot be read; WalCorruptionException if its log
    // or snapshots are inconsistent or a logged change cannot be replayed;
    // and whatever load() throws for an unreadable snapshot. A torn final
    // log record -- a change whose call never returned -- is removed.
    // clock: see Clock; empty means std::chrono::system_clock::now.
    static std::unique_ptr<DataDirectory> open(const std::filesystem::path& directory,
                                               const domain::Currency& currencyIfNew, Clock clock = {});

    ~DataDirectory();
    DataDirectory(const DataDirectory&) = delete;
    DataDirectory& operator=(const DataDirectory&) = delete;
    DataDirectory(DataDirectory&&) = delete;
    DataDirectory& operator=(DataDirectory&&) = delete;

    const domain::ChartOfAccounts& chart() const noexcept { return *state_.chart; }
    const ledger::Ledger& ledger() const noexcept { return *state_.ledger; }
    const computed::ComputedAccountRegistry& computedAccounts() const noexcept { return *state_.computedAccounts; }

    // Held while reading the ledger from a thread other than the one
    // making changes (see above). Shared: readers do not block each other.
    std::shared_lock<std::shared_mutex> lockForReading() const { return std::shared_lock<std::shared_mutex>(stateMutex_); }

    // The changes, each with the contract above and otherwise exactly
    // like the operation it names: ChartOfAccounts::addRootAccount(),
    // posting::addChildAccount() (parent must belong to chart()),
    // posting::post() (for standard and closing entries alike),
    // Ledger::defineAccountingPeriod() / closeAccountingPeriod(), and
    // ComputedAccountRegistry::define().
    const domain::Account& addRootAccount(domain::AccountCode code, std::string name, domain::AccountType type);
    const domain::Account& addChildAccount(const domain::Account& parent, domain::AccountCode code, std::string name);
    ledger::PostingId post(const domain::JournalEntry& entry);

    // posting::submit(): a posting request that may be a retry. A replay
    // -- the same request under a key already in the ledger -- returns
    // the earlier posting and is not logged, since it changes nothing;
    // that posting is durable already (the ledger is never ahead of its
    // log), including one whose success was never reported because the
    // process stopped. Anything else is posted and logged like post(),
    // with its metadata.
    //
    // Every new posting (post() and close too) is recorded at
    // ledger().nextRecordedAt(clock()): read once, before the record is
    // logged, and logged with it, so replaying the log after a crash
    // reproduces it exactly. The directory, not the caller, says when it
    // recorded a change: metadata.recordedAt must be empty
    // (std::invalid_argument otherwise). A replay keeps the original time.
    posting::PostingOutcome submit(const domain::JournalEntry& entry, const ledger::PostingMetadata& metadata);
    void defineAccountingPeriod(const domain::Period& period);
    void closeAccountingPeriod(const domain::Period& period);
    void defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource);

    // Snapshots the ledger and starts a new, empty log (see above).
    // Returns false, doing nothing, if no change was made since the last
    // checkpoint. Throws PersistenceException if it fails; whether the
    // directory stays usable then depends on how far it got (see
    // isBroken()), and reopening recovers either way.
    bool checkpoint();

    // True once the directory refuses further changes (see above).
    bool isBroken() const noexcept { return broken_; }

    const std::filesystem::path& path() const noexcept { return directory_; }

    // The sequence number of the last change made (0 if none ever was),
    // and of the change the newest snapshot was taken after.
    std::uint64_t lastChange() const noexcept;
    std::uint64_t lastCheckpoint() const noexcept { return snapshotSequence_; }

    // What opening the directory recovered: the number of changes replayed
    // from the log on top of the snapshot, and the size of a torn final
    // record removed from it.
    std::uint64_t replayedChanges() const noexcept { return replayedChanges_; }
    std::size_t discardedTailBytes() const noexcept { return discardedTailBytes_; }

private:
    DataDirectory(std::filesystem::path directory, std::unique_ptr<detail::LockedFile> lock);

    // Appends record to the log, then calls apply and returns what it
    // returns. Refuses if broken; becomes broken if the log fails, or if
    // apply throws after the record was logged.
    template <typename Apply>
    decltype(auto) logThenApply(const std::string& record, Apply&& apply);
    void ensureUsable() const;

    std::filesystem::path directory_;
    std::unique_ptr<detail::LockedFile> lock_;
    Clock clock_;
    LoadedSession state_;
    std::unique_ptr<detail::WriteAheadLog> log_;
    std::uint64_t snapshotSequence_ = 0;
    std::uint64_t replayedChanges_ = 0;
    std::size_t discardedTailBytes_ = 0;
    bool broken_ = false;
    // Exclusive while a change is made in memory; shared by readers.
    mutable std::shared_mutex stateMutex_;
};

} // namespace ledgercore::persistence

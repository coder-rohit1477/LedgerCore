#pragma once

#include <atomic>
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
// Threads and group commit. Any number of threads may make changes at
// once. They take turns in arrival order (first come, first served, so no
// caller can be overtaken indefinitely). During its turn a change is
// checked against every change before it -- durable or not yet -- made to
// the working copy (below), and queued; a turn does no I/O. Its caller
// then waits until the change is durable. Whichever waiting caller finds
// no sync in progress leads the next one: it writes every change queued so
// far to the log in one write, syncs once, and so makes them all durable
// -- one sync serves as many changes as arrived while the previous one ran.
//
// To check a change against changes not yet durable without letting
// anyone see those, the directory keeps two copies of the ledger: a
// working copy, which changes are checked against and made to during their
// turn, and the durable copy, which is what chart(), ledger()
// and computedAccounts() return. After each sync, the leader brings the
// durable copy up to date by replaying the newly durable records into it
// with the same code that opening the directory uses to recover -- so the
// ledger served is, by construction, the ledger a restart would recover.
// The cost is memory: the ledger is held twice.
//
// A change returns once it is durable and in the durable copy. Any number
// of threads may read chart(), ledger() and computedAccounts()
// concurrently with changes, provided they hold lockForReading() for as
// long as they use them. The durable copy is locked exclusively only
// while newly durable records are replayed into it, so readers never wait
// for a sync, and never see a change that a crash could take back. If a
// write or sync fails, every change not yet durable fails with it (its
// outcome is unknown) and the directory refuses further changes. A change
// refused during its turn -- by its own checks, or because its record is
// too large for the log -- changes nothing and does not stop the
// directory.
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

    const domain::ChartOfAccounts& chart() const noexcept { return *durable_.chart; }
    const ledger::Ledger& ledger() const noexcept { return *durable_.ledger; }
    const computed::ComputedAccountRegistry& computedAccounts() const noexcept { return *durable_.computedAccounts; }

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
    // The same, naming the parent by code: it is looked up when the change
    // takes its turn, so it may be an account added by a change not yet
    // durable. posting::AccountNotFoundException if no account has
    // parentCode.
    const domain::Account& addChildAccount(const domain::AccountCode& parentCode, domain::AccountCode code,
                                           std::string name);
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

    // A posting request built from the ledger it will be posted to.
    struct PostingRequest {
        domain::JournalEntry entry;
        ledger::PostingMetadata metadata;
    };
    using BuildPosting = std::function<PostingRequest(const domain::ChartOfAccounts&, const ledger::Ledger&)>;
    // submit(build(chart, ledger)), where build runs when the change takes
    // its turn, against the working copy -- every change before it,
    // durable or not -- so nothing can change between building a request
    // and submitting it (e.g. a reversal built from its original, or a
    // closing entry from the balances it closes). build must not call this
    // directory, and must not keep references into what it is given.
    posting::PostingOutcome submit(const BuildPosting& build);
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
    bool isBroken() const noexcept { return broken_.load(std::memory_order_acquire); }

    const std::filesystem::path& path() const noexcept { return directory_; }

    // The sequence number of the last durable change (0 if none ever was),
    // and of the change the newest snapshot was taken after.
    std::uint64_t lastChange() const noexcept { return durableSequence_.load(std::memory_order_acquire); }
    std::uint64_t lastCheckpoint() const noexcept { return snapshotSequence_.load(std::memory_order_acquire); }

    // What opening the directory recovered: the number of changes replayed
    // from the log on top of the snapshot, and the size of a torn final
    // record removed from it.
    std::uint64_t replayedChanges() const noexcept { return replayedChanges_; }

    // How many times the log has been synced since the directory was
    // opened, each sync making one or more changes durable: with
    // lastChange(), how well concurrent changes are sharing syncs.
    std::uint64_t syncCount() const noexcept { return syncCount_.load(std::memory_order_acquire); }
    std::size_t discardedTailBytes() const noexcept { return discardedTailBytes_; }

private:
    DataDirectory(std::filesystem::path directory, std::unique_ptr<detail::LockedFile> lock);

    struct Pipeline;  // the turn order, the records awaiting a write and sync, and who is leading
    class Turn;       // holds the turn: the only change being checked, written and made

    // During a turn: calls apply to make the change to the working copy,
    // then queues record for the next leader to write and sync, and
    // returns its sequence number. Throws, changing nothing, if record is
    // too large for the log or apply throws.
    template <typename Apply>
    std::uint64_t applyThenQueue(std::string record, Apply&& apply);
    // Returns once change sequence is durable and in the durable copy,
    // leading the next write and sync if none is in progress. Throws if
    // the directory failed before it was.
    void waitUntilDurable(std::uint64_t sequence);
    // During a turn: the sequence number of the last change queued.
    std::uint64_t lastQueued() const;
    // Stops all changes: everyone waiting for a sync gets an exception.
    void fail() noexcept;
    void ensureUsable() const;
    // The durable copy's account with code, which must exist.
    const domain::Account& durableAccount(const domain::AccountCode& code) const;

    std::filesystem::path directory_;
    std::unique_ptr<detail::LockedFile> lock_;
    Clock clock_;
    LoadedSession durable_;  // what readers see: every durable change
    LoadedSession working_;  // every change written: checked against and made during turns
    std::unique_ptr<detail::WriteAheadLog> log_;
    std::unique_ptr<Pipeline> pipeline_;
    std::atomic<std::uint64_t> durableSequence_{0};
    std::atomic<std::uint64_t> snapshotSequence_{0};
    std::atomic<std::uint64_t> syncCount_{0};
    std::uint64_t replayedChanges_ = 0;
    std::size_t discardedTailBytes_ = 0;
    std::atomic<bool> broken_{false};
    // Exclusive while durable records are replayed into the durable copy;
    // shared by readers.
    mutable std::shared_mutex stateMutex_;
};

} // namespace ledgercore::persistence

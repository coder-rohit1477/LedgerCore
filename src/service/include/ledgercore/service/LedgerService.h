#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/posting/PostingEngine.h"

namespace ledgercore::service {

// The service has stopped serving (see LedgerService). Not a
// LedgerException: it says nothing about the request, only that this
// process can no longer be trusted to answer it -- restart it.
class ServiceUnavailableException : public std::runtime_error {
public:
    explicit ServiceUnavailableException(const std::string& message) : std::runtime_error(message) {}
};

// A ledger in a data directory, safe to use from any number of threads at
// once: the layer a network server is built on, independent of its
// protocol.
//
// Concurrency. Changes take turns in arrival order -- a ledger needs one
// total order of postings -- and share syncs: every change written while a
// sync runs is made durable by the next one (group commit; see
// persistence::DataDirectory), so throughput grows with the number of
// concurrent callers instead of being one change per sync. Reads run in
// parallel with each other and with changes: a reader waits only while
// changes already durable are made in memory (microseconds), never for a
// sync, and never sees a change a crash could take back.
//
// Failure. If a change leaves the data directory unable to continue -- a
// failed write or sync of its log, whose outcome is then unknown -- the
// service stops serving: every later call throws
// ServiceUnavailableException, and healthy() is false. It does not try to
// recover in place. The process should exit; reopening the directory
// recovers whatever the log durably holds (crash-only design: recovery is
// the code that runs at every start, so it is the code that is tested).
//
// Every other failure is the change's own -- the exception its domain
// operation throws (e.g. an unbalanced entry, an unknown account) -- and
// leaves both the ledger and the service unchanged.
class LedgerService {
public:
    // Takes over an open data directory. Throws std::invalid_argument for
    // nullptr.
    explicit LedgerService(std::unique_ptr<persistence::DataDirectory> directory);
    ~LedgerService();

    LedgerService(const LedgerService&) = delete;
    LedgerService& operator=(const LedgerService&) = delete;
    LedgerService(LedgerService&&) = delete;
    LedgerService& operator=(LedgerService&&) = delete;

    // The state a read sees: one consistent point in the ledger's history.
    struct View {
        const domain::ChartOfAccounts& chart;
        const ledger::Ledger& ledger;
        const computed::ComputedAccountRegistry& computedAccounts;
    };

    // Runs read(view) under the read lock and returns its result -- by
    // value (auto never deduces a reference): nothing read may refer into
    // the ledger once the lock is released. read must not call back into
    // this service.
    template <typename Read>
    auto read(Read&& read) const {
        ensureServing();
        const auto lock = directory_->lockForReading();
        const View view{directory_->chart(), directory_->ledger(), directory_->computedAccounts()};
        return std::forward<Read>(read)(view);
    }

    // Changes: each is durable once it returns, and throws what its domain
    // operation throws (see persistence::DataDirectory).
    domain::AccountId addRootAccount(domain::AccountCode code, std::string name, domain::AccountType type);
    // posting::AccountNotFoundException if no account has parentCode.
    domain::AccountId addChildAccount(const domain::AccountCode& parentCode, domain::AccountCode code,
                                      std::string name);
    // posting::submit(): a retry under the same idempotency key is answered
    // with the earlier posting, unlogged.
    posting::PostingOutcome submit(const domain::JournalEntry& entry, const ledger::PostingMetadata& metadata);
    // The reversal of original (posting::reversalOf()), dated date, with
    // key if given -- built and posted under one lock, so original cannot
    // change in between.
    posting::PostingOutcome reverse(ledger::PostingId original, std::chrono::system_clock::time_point date,
                                    std::string description, std::optional<ledger::IdempotencyKey> key);
    // Closes every Revenue/Expense balance before cutoff into
    // retainedEarnings (closing::planClosing(), then a post). Not
    // idempotent: the closing entry depends on the ledger at the time.
    // posting::AccountNotFoundException if no account has that code.
    ledger::PostingId close(const domain::AccountCode& retainedEarnings, std::chrono::system_clock::time_point cutoff);
    void defineAccountingPeriod(const domain::Period& period);
    void closeAccountingPeriod(const domain::Period& period);
    void defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource);

    // persistence::DataDirectory::checkpoint(). Changes wait for it (it
    // takes its turn like a change); reads do not.
    bool checkpoint();

    struct Status {
        bool serving = true;
        std::uint64_t lastChange = 0;
        std::uint64_t lastCheckpoint = 0;
    };
    Status status() const;

    // False once the service has stopped serving (see above).
    bool serving() const noexcept { return serving_.load(std::memory_order_acquire); }

private:
    void ensureServing() const;

    // Runs change(directory); stops serving if it leaves the directory
    // unable to continue.
    template <typename Change>
    auto change(Change&& change);

    std::unique_ptr<persistence::DataDirectory> directory_;
    std::atomic<bool> serving_{true};
};

} // namespace ledgercore::service

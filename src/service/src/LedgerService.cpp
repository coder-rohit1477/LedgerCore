#include "ledgercore/service/LedgerService.h"

#include <utility>

#include "ledgercore/closing/ClosingEngine.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/posting/PostingExceptions.h"

namespace ledgercore::service {

namespace {

const domain::Account& requireAccount(const domain::ChartOfAccounts& chart, const domain::AccountCode& code) {
    const domain::Account* account = chart.findByCode(code);
    if (account == nullptr) {
        throw posting::AccountNotFoundException("No account found with code " + code.value());
    }
    return *account;
}

} // namespace

LedgerService::LedgerService(std::unique_ptr<persistence::DataDirectory> directory)
    : directory_(std::move(directory)) {
    if (directory_ == nullptr) {
        throw std::invalid_argument("LedgerService needs an open data directory");
    }
}

LedgerService::~LedgerService() = default;

void LedgerService::ensureServing() const {
    if (!serving()) {
        throw ServiceUnavailableException("the ledger service has stopped after a write-ahead log failure; "
                                          "restart it to recover from the data directory");
    }
}

template <typename Change>
auto LedgerService::change(Change&& change) {
    const std::lock_guard<std::mutex> onlyChange(changeMutex_);
    ensureServing();
    try {
        return std::forward<Change>(change)(*directory_);
    } catch (...) {
        if (directory_->isBroken()) {
            serving_.store(false, std::memory_order_release);
        }
        throw;
    }
}

domain::AccountId LedgerService::addRootAccount(domain::AccountCode code, std::string name, domain::AccountType type) {
    return change([&](persistence::DataDirectory& directory) {
        return directory.addRootAccount(std::move(code), std::move(name), type).id();
    });
}

domain::AccountId LedgerService::addChildAccount(const domain::AccountCode& parentCode, domain::AccountCode code,
                                                 std::string name) {
    return change([&](persistence::DataDirectory& directory) {
        const domain::Account& parent = requireAccount(directory.chart(), parentCode);
        return directory.addChildAccount(parent, std::move(code), std::move(name)).id();
    });
}

posting::PostingOutcome LedgerService::submit(const domain::JournalEntry& entry,
                                              const ledger::PostingMetadata& metadata) {
    return change([&](persistence::DataDirectory& directory) { return directory.submit(entry, metadata); });
}

posting::PostingOutcome LedgerService::reverse(ledger::PostingId original, std::chrono::system_clock::time_point date,
                                               std::string description, std::optional<ledger::IdempotencyKey> key) {
    return change([&](persistence::DataDirectory& directory) {
        ledger::PostingMetadata metadata;
        metadata.idempotencyKey = std::move(key);
        metadata.reverses = original;
        return directory.submit(posting::reversalOf(directory.ledger(), original, date, std::move(description)),
                                metadata);
    });
}

ledger::PostingId LedgerService::close(const domain::AccountCode& retainedEarnings,
                                       std::chrono::system_clock::time_point cutoff) {
    return change([&](persistence::DataDirectory& directory) {
        const domain::Account& destination = requireAccount(directory.chart(), retainedEarnings);
        const closing::ClosingPlan plan =
            closing::planClosing(directory.chart(), directory.ledger(), destination.id(), cutoff);
        return directory.post(plan.entry);
    });
}

void LedgerService::defineAccountingPeriod(const domain::Period& period) {
    change([&](persistence::DataDirectory& directory) { directory.defineAccountingPeriod(period); });
}

void LedgerService::closeAccountingPeriod(const domain::Period& period) {
    change([&](persistence::DataDirectory& directory) { directory.closeAccountingPeriod(period); });
}

void LedgerService::defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource) {
    change([&](persistence::DataDirectory& directory) {
        directory.defineComputedAccount(std::move(name), std::move(formulaSource));
    });
}

bool LedgerService::checkpoint() {
    return change([](persistence::DataDirectory& directory) { return directory.checkpoint(); });
}

LedgerService::Status LedgerService::status() const {
    const std::lock_guard<std::mutex> noChange(changeMutex_);
    Status status;
    status.serving = serving();
    status.lastChange = directory_->lastChange();
    status.lastCheckpoint = directory_->lastCheckpoint();
    return status;
}

} // namespace ledgercore::service

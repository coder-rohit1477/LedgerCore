#include "LedgerSession.h"

#include <chrono>
#include <memory>
#include <stdexcept>
#include <utility>

#include "ledgercore/posting/PostingEngine.h"

namespace ledgercore::cli {

LedgerSession::LedgerSession(domain::Currency currency)
    : chart_(std::make_unique<domain::ChartOfAccounts>()),
      ledger_(std::make_unique<ledger::Ledger>(std::move(currency))),
      computedAccounts_(std::make_unique<computed::ComputedAccountRegistry>()) {}

LedgerSession::LedgerSession(std::unique_ptr<persistence::DataDirectory> directory)
    : directory_(std::move(directory)) {}

LedgerSession::~LedgerSession() = default;

const domain::ChartOfAccounts& LedgerSession::chart() const noexcept {
    return directory_ ? directory_->chart() : *chart_;
}

const ledger::Ledger& LedgerSession::ledger() const noexcept {
    return directory_ ? directory_->ledger() : *ledger_;
}

const computed::ComputedAccountRegistry& LedgerSession::computedAccounts() const noexcept {
    return directory_ ? directory_->computedAccounts() : *computedAccounts_;
}

const domain::Account& LedgerSession::addRootAccount(domain::AccountCode code, std::string name,
                                                     domain::AccountType type) {
    if (directory_) {
        return directory_->addRootAccount(std::move(code), std::move(name), type);
    }
    return chart_->addRootAccount(std::move(code), std::move(name), type);
}

const domain::Account& LedgerSession::addChildAccount(const domain::Account& parent, domain::AccountCode code,
                                                      std::string name) {
    if (directory_) {
        return directory_->addChildAccount(parent, std::move(code), std::move(name));
    }
    // posting::addChildAccount() needs the chart's own, mutable Account.
    // A parent that is not this chart's is rejected by the check
    // (ForeignAccountException), exactly as addChildAccount() would.
    domain::Account* owned = chart_->findByCode(parent.code());
    if (owned != &parent) {
        posting::checkCanAddChildAccount(*chart_, *ledger_, parent, code, name);
        throw std::logic_error("posting::checkCanAddChildAccount() accepted a parent from another chart");
    }
    return posting::addChildAccount(*chart_, *ledger_, *owned, std::move(code), std::move(name));
}

// An in-memory session records the time of each new posting as a data
// directory does (see DataDirectory::submit()), so a saved session keeps
// it. A replayed request keeps its original time: posting::submit()
// matches on the entry and reverses, not on recordedAt.
ledger::PostingMetadata LedgerSession::recordedNow(ledger::PostingMetadata metadata) const {
    metadata.recordedAt = ledger_->nextRecordedAt(std::chrono::system_clock::now());
    return metadata;
}

posting::PostingOutcome LedgerSession::submit(const domain::JournalEntry& entry,
                                              const ledger::PostingMetadata& metadata) {
    if (directory_ != nullptr) {
        return directory_->submit(entry, metadata);  // records the time itself
    }
    return posting::submit(entry, recordedNow(metadata), *chart_, *ledger_);
}

ledger::PostingId LedgerSession::post(const domain::JournalEntry& entry) {
    if (directory_) {
        return directory_->post(entry);
    }
    return posting::post(entry, recordedNow(ledger::PostingMetadata{}), *chart_, *ledger_);
}

void LedgerSession::defineAccountingPeriod(const domain::Period& period) {
    if (directory_) {
        directory_->defineAccountingPeriod(period);
    } else {
        ledger_->defineAccountingPeriod(period);
    }
}

void LedgerSession::closeAccountingPeriod(const domain::Period& period) {
    if (directory_) {
        directory_->closeAccountingPeriod(period);
    } else {
        ledger_->closeAccountingPeriod(period);
    }
}

void LedgerSession::defineComputedAccount(formula::ComputedAccountName name, std::string formulaSource) {
    if (directory_) {
        directory_->defineComputedAccount(std::move(name), std::move(formulaSource));
    } else {
        computedAccounts_->define(std::move(name), std::move(formulaSource));
    }
}

void LedgerSession::replaceState(persistence::LoadedSession loaded) {
    if (directory_) {
        throw std::logic_error("a durable session's state can only change through its data directory");
    }
    chart_ = std::move(loaded.chart);
    ledger_ = std::move(loaded.ledger);
    computedAccounts_ = std::move(loaded.computedAccounts);
}

} // namespace ledgercore::cli

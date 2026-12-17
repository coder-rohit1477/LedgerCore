// In-memory costs of the engine, with Google Benchmark: posting, a retried
// request, reports, and loading a snapshot (which replays every entry
// through the posting engine). No durability here -- see
// DurableBenchmarks.cpp for what a sync costs.

#include <benchmark/benchmark.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/SessionStore.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/trialbalance/TrialBalance.h"

namespace {

namespace fs = std::filesystem;
using namespace ledgercore;

constexpr int kAccountsPerType = 10;  // 50 leaf accounts in 5 groups

std::chrono::system_clock::time_point day(std::int64_t n) {
    return std::chrono::system_clock::time_point{} + std::chrono::seconds(1767225600 + n * 86400);
}

// A chart of 5 groups x 10 leaves and a ledger; entries() makes realistic
// two- to four-line entries spread over the leaves and over a year.
class Books {
public:
    Books() : ledger_(domain::Currency("USD")) {
        const std::vector<std::pair<domain::AccountType, std::string>> groups{
            {domain::AccountType::Asset, "1"},
            {domain::AccountType::Liability, "2"},
            {domain::AccountType::Equity, "3"},
            {domain::AccountType::Revenue, "4"},
            {domain::AccountType::Expense, "5"}};
        for (const auto& [type, prefix] : groups) {
            domain::Account& group = chart_.addRootAccount(domain::AccountCode(prefix + "000"), "Group " + prefix, type);
            for (int i = 1; i <= kAccountsPerType; ++i) {
                leaves_.push_back(posting::addChildAccount(chart_, ledger_, group,
                                                           domain::AccountCode(prefix + std::to_string(100 + i)), "Leaf")
                                      .id());
            }
        }
    }

    domain::JournalEntry entry(std::int64_t n) const {
        std::mt19937_64 rng(static_cast<std::uint64_t>(n));
        const auto pick = [&] { return leaves_[rng() % leaves_.size()]; };
        const domain::Currency usd("USD");
        const std::int64_t a = 100 + static_cast<std::int64_t>(rng() % 100000);
        const std::int64_t b = 100 + static_cast<std::int64_t>(rng() % 100000);
        std::vector<domain::JournalEntryLine> lines{
            domain::JournalEntryLine::debit(pick(), domain::Money::ofMinorUnits(a, usd)),
            domain::JournalEntryLine::credit(pick(), domain::Money::ofMinorUnits(a, usd))};
        if (n % 3 == 0) {
            lines.push_back(domain::JournalEntryLine::debit(pick(), domain::Money::ofMinorUnits(b, usd)));
            lines.push_back(domain::JournalEntryLine::credit(pick(), domain::Money::ofMinorUnits(b, usd)));
        }
        return domain::JournalEntry::create(day(n % 365), "Entry " + std::to_string(n), std::move(lines));
    }

    void postMany(std::int64_t count) {
        for (std::int64_t n = 0; n < count; ++n) {
            ledger::PostingMetadata metadata;
            metadata.idempotencyKey = ledger::IdempotencyKey("k-" + std::to_string(n));
            posting::post(entry(n), metadata, chart_, ledger_);
        }
    }

    domain::ChartOfAccounts& chart() { return chart_; }
    ledger::Ledger& ledger() { return ledger_; }
    computed::ComputedAccountRegistry& computed() { return computed_; }

private:
    domain::ChartOfAccounts chart_;
    ledger::Ledger ledger_;
    computed::ComputedAccountRegistry computed_;
    std::vector<domain::AccountId> leaves_;
};

// One validated, atomic posting into a ledger that keeps growing.
void BM_Post(benchmark::State& state) {
    Books books;
    std::vector<domain::JournalEntry> entries;
    for (std::int64_t n = 0; n < 4096; ++n) {
        entries.push_back(books.entry(n));
    }
    std::size_t i = 0;
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(posting::post(entries[i++ % entries.size()], books.chart(), books.ledger()));
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Post);

// The same, with an idempotency key: validating the key (as every request
// does) and indexing it on commit. Building the key is timed on purpose:
// Pause/ResumeTiming would cost more than what is measured.
void BM_PostWithKey(benchmark::State& state) {
    Books books;
    std::vector<domain::JournalEntry> entries;
    for (std::int64_t n = 0; n < 4096; ++n) {
        entries.push_back(books.entry(n));
    }
    std::int64_t i = 0;
    for (auto _ : state) {
        (void)_;
        ledger::PostingMetadata metadata;
        metadata.idempotencyKey = ledger::IdempotencyKey("order-" + std::to_string(i));
        benchmark::DoNotOptimize(posting::post(entries[static_cast<std::size_t>(i++ % 4096)], metadata, books.chart(),
                                               books.ledger()));
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_PostWithKey);

// A retried request: found by key, compared, answered -- nothing posted.
void BM_SubmitRetry(benchmark::State& state) {
    Books books;
    books.postMany(10000);
    const domain::JournalEntry entry = books.entry(1234);
    ledger::PostingMetadata metadata;
    metadata.idempotencyKey = ledger::IdempotencyKey("k-1234");
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(posting::submit(entry, metadata, books.chart(), books.ledger()));
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_SubmitRetry);

// A cumulative trial balance: O(accounts), from the ledger's running
// balances, whatever the history's length.
void BM_TrialBalance(benchmark::State& state) {
    Books books;
    books.postMany(state.range(0));
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(trialbalance::TrialBalance::generate(books.chart(), books.ledger()));
    }
}
BENCHMARK(BM_TrialBalance)->Arg(1000)->Arg(10000)->Arg(100000)->Unit(benchmark::kMicrosecond);

// As of a date: replays the history up to it, so O(entries).
void BM_TrialBalanceAsOf(benchmark::State& state) {
    Books books;
    books.postMany(state.range(0));
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(trialbalance::TrialBalance::generateAsOf(books.chart(), books.ledger(), day(182)));
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_TrialBalanceAsOf)->Arg(1000)->Arg(10000)->Arg(100000)->Unit(benchmark::kMillisecond);

fs::path benchFile(const std::string& name) {
    return fs::temp_directory_path() / ("ledgercore_bench_" + name + ".snapshot");
}

// Loading a snapshot of N entries: parsing plus replaying every entry
// through posting::post() -- what a restart from a checkpoint costs.
void BM_LoadSnapshot(benchmark::State& state) {
    Books books;
    books.postMany(state.range(0));
    const fs::path path = benchFile("load_" + std::to_string(state.range(0)));
    persistence::save(books.chart(), books.ledger(), books.computed(), path);
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(persistence::load(path));
    }
    state.SetItemsProcessed(state.iterations() * state.range(0));
    state.counters["bytes"] = static_cast<double>(fs::file_size(path));
    std::error_code ec;
    fs::remove(path, ec);
}
BENCHMARK(BM_LoadSnapshot)->Arg(1000)->Arg(10000)->Arg(100000)->Unit(benchmark::kMillisecond);

} // namespace

BENCHMARK_MAIN();

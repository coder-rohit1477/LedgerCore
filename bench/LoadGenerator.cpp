// ledgercore-loadgen: closed-loop load against a fresh data directory, to
// measure what durability costs and how it scales with concurrent clients.
//
// Each client thread sends one request, waits for the answer, and sends the
// next (a closed loop: offered load adapts to the system, as real clients
// waiting on a reply do). Every request is a new two-line posting with its
// own idempotency key, so every one is logged and synced before it is
// answered. Samples from a warm-up are discarded.
//
// Targets:
//   sync     the ceiling: append a ~200-byte record to a file and sync it,
//            with the same primitive the write-ahead log uses (one thread;
//            --clients is ignored)
//   service  LedgerService::submit, in process: validation, the log, the
//            sync, and applying the change -- no network
//   http     POST /v1/entries over loopback to an in-process server with
//            keep-alive connections (client and server share the machine)
//
// Output: one Markdown table row per client count.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "PlatformFile.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/service/LedgerService.h"

#ifdef LEDGERCORE_LOADGEN_HTTP
#include <httplib.h>

#include "ledgercore/server/Api.h"
#include "ledgercore/server/Server.h"
#endif

namespace {

namespace fs = std::filesystem;
using namespace ledgercore;
using Clock = std::chrono::steady_clock;

struct Options {
    std::string target;
    std::vector<int> clients{1};
    double seconds = 5.0;
    double warmupSeconds = 1.0;
    fs::path directory;
    bool keep = false;
};

[[noreturn]] void usage(const std::string& problem) {
    std::cerr << "ledgercore-loadgen: " << problem << "\n"
              << "usage: ledgercore-loadgen --target sync|service|http --dir <parent directory>\n"
              << "                          [--clients 1,4,16] [--seconds 5] [--warmup 1] [--keep]\n";
    std::exit(2);
}

std::vector<int> parseClients(const std::string& text) {
    std::vector<int> clients;
    std::stringstream in(text);
    std::string item;
    while (std::getline(in, item, ',')) {
        try {
            std::size_t used = 0;
            const int n = std::stoi(item, &used);
            if (used != item.size() || n < 1 || n > 1024) {
                throw std::invalid_argument(item);
            }
            clients.push_back(n);
        } catch (const std::exception&) {
            usage("--clients takes a comma-separated list of 1..1024, not \"" + text + "\"");
        }
    }
    if (clients.empty()) {
        usage("--clients is empty");
    }
    return clients;
}

double parseSeconds(const std::string& flag, const std::string& text) {
    const std::string problem = flag + " takes a number of seconds from 0 to 3600, not \"" + text + "\"";
    double value = 0;
    std::size_t used = 0;
    try {
        value = std::stod(text, &used);
    } catch (const std::exception&) {
        usage(problem);
    }
    if (used != text.size() || !(value >= 0 && value <= 3600)) {
        usage(problem);
    }
    return value;
}

Options parse(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        const auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage(flag + " needs a value");
            }
            return argv[++i];
        };
        if (flag == "--target") {
            options.target = value();
        } else if (flag == "--clients") {
            options.clients = parseClients(value());
        } else if (flag == "--seconds") {
            options.seconds = parseSeconds(flag, value());
        } else if (flag == "--warmup") {
            options.warmupSeconds = parseSeconds(flag, value());
        } else if (flag == "--dir") {
            options.directory = value();
        } else if (flag == "--keep") {
            options.keep = true;
        } else {
            usage("unknown argument \"" + flag + "\"");
        }
    }
    if (options.target != "sync" && options.target != "service" && options.target != "http") {
        usage("--target must be sync, service or http");
    }
#ifndef LEDGERCORE_LOADGEN_HTTP
    if (options.target == "http") {
        usage("--target http needs a build with LEDGERCORE_BUILD_SERVER=ON");
    }
#endif
    if (options.directory.empty()) {
        usage("--dir is required: where to create the run's data directory");
    }
    return options;
}

struct Result {
    std::uint64_t operations = 0;            // completed inside the window
    double seconds = 0;                      // the window
    std::vector<std::int64_t> latenciesNs;   // sorted
    std::uint64_t fewestPerClient = 0;       // completed inside the window,
    std::uint64_t mostPerClient = 0;         // by the least and most served client
};

double percentileMicros(const std::vector<std::int64_t>& sorted, double p) {
    if (sorted.empty()) {
        return 0;
    }
    const auto rank = static_cast<std::size_t>(std::lround(p * static_cast<double>(sorted.size() - 1)));
    return static_cast<double>(sorted[rank]) / 1000.0;
}

// Runs `clients` closed-loop threads; request(thread, n) performs one
// request. Throughput counts the requests completed inside the window
// (after the warm-up, before the end). Latency samples every request
// completed after the warm-up -- including one still in flight at the end,
// which each client finishes before stopping: leaving those out would drop
// exactly the slowest requests (a client starved of a lock, say).
template <typename Request>
Result drive(int clients, const Options& options, Request request) {
    const Clock::time_point start = Clock::now();
    const auto warmupEnd = start + std::chrono::duration_cast<Clock::duration>(
                                       std::chrono::duration<double>(options.warmupSeconds));
    const auto end = warmupEnd + std::chrono::duration_cast<Clock::duration>(
                                     std::chrono::duration<double>(options.seconds));
    std::vector<std::vector<std::int64_t>> samples(static_cast<std::size_t>(clients));
    std::vector<std::uint64_t> inWindow(static_cast<std::size_t>(clients), 0);
    std::vector<std::exception_ptr> failures(static_cast<std::size_t>(clients));
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(clients));
    for (int t = 0; t < clients; ++t) {
        threads.emplace_back([&, t] {
            try {
                for (std::uint64_t n = 0;; ++n) {
                    const Clock::time_point before = Clock::now();
                    if (before >= end) {
                        return;
                    }
                    request(t, n);
                    const Clock::time_point after = Clock::now();
                    if (after >= warmupEnd) {
                        samples[static_cast<std::size_t>(t)].push_back(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(after - before).count());
                        if (after <= end) {
                            ++inWindow[static_cast<std::size_t>(t)];
                        }
                    }
                }
            } catch (...) {
                failures[static_cast<std::size_t>(t)] = std::current_exception();
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    for (const std::exception_ptr& failure : failures) {
        if (failure) {
            std::rethrow_exception(failure);
        }
    }
    Result result;
    for (const auto& perThread : samples) {
        result.latenciesNs.insert(result.latenciesNs.end(), perThread.begin(), perThread.end());
    }
    std::sort(result.latenciesNs.begin(), result.latenciesNs.end());
    for (const std::uint64_t completed : inWindow) {
        result.operations += completed;
    }
    result.fewestPerClient = *std::min_element(inWindow.begin(), inWindow.end());
    result.mostPerClient = *std::max_element(inWindow.begin(), inWindow.end());
    result.seconds = options.seconds;
    return result;
}

std::string keyFor(int thread, std::uint64_t n) {
    return "c" + std::to_string(thread) + "-" + std::to_string(n);
}

// A fresh, empty data directory with a cash and a sales account.
std::unique_ptr<service::LedgerService> openService(const fs::path& path) {
    auto service = std::make_unique<service::LedgerService>(
        persistence::DataDirectory::open(path, domain::Currency("USD")));
    service->addRootAccount(domain::AccountCode("1000"), "Cash", domain::AccountType::Asset);
    service->addRootAccount(domain::AccountCode("4000"), "Sales", domain::AccountType::Revenue);
    return service;
}

Result runSync(const fs::path& path, const Options& options) {
    fs::create_directories(path);
    std::ofstream(path / "records", std::ios::binary).close();  // LockedFile opens an existing file
    persistence::detail::LockedFile file(path / "records");
    const std::string record(200, 'x');
    std::uint64_t offset = 0;
    return drive(1, options, [&](int, std::uint64_t) {
        file.writeAt(offset, record);
        file.sync();
        offset += record.size();
    });
}

Result runService(const fs::path& path, int clients, const Options& options) {
    const auto ledgerService = openService(path);
    const auto [cash, sales] = ledgerService->read([](const service::LedgerService::View& view) {
        return std::make_pair(view.chart.findByCode(domain::AccountCode("1000"))->id(),
                              view.chart.findByCode(domain::AccountCode("4000"))->id());
    });
    const domain::Currency usd("USD");
    const auto date = std::chrono::system_clock::time_point{} + std::chrono::seconds(1772409600);  // 2026-03-02
    const domain::AccountId debit = cash;
    const domain::AccountId credit = sales;
    return drive(clients, options, [&](int thread, std::uint64_t n) {
        const domain::Money amount = domain::Money::ofMinorUnits(100 + static_cast<std::int64_t>(n % 1000), usd);
        const domain::JournalEntry entry = domain::JournalEntry::create(
            date, "Order", {domain::JournalEntryLine::debit(debit, amount), domain::JournalEntryLine::credit(credit, amount)});
        ledger::PostingMetadata metadata;
        metadata.idempotencyKey = ledger::IdempotencyKey(keyFor(thread, n));
        if (ledgerService->submit(entry, metadata).replayed) {
            throw std::logic_error("a new key was answered as a replay");
        }
    });
}

#ifdef LEDGERCORE_LOADGEN_HTTP
Result runHttp(const fs::path& path, int clients, const Options& options) {
    const auto ledgerService = openService(path);
    const server::Api api(*ledgerService);
    server::ServerOptions serverOptions;
    serverOptions.port = 0;
    serverOptions.threads = static_cast<std::size_t>(clients) + 2;
    serverOptions.maxQueuedConnections = static_cast<std::size_t>(clients) * 2 + 16;
    server::Server server(api, serverOptions);
    const int port = server.bind();
    std::thread serving([&server] { server.run(); });

    std::vector<std::unique_ptr<httplib::Client>> connections;
    for (int t = 0; t < clients; ++t) {
        connections.push_back(std::make_unique<httplib::Client>("127.0.0.1", port));
        connections.back()->set_keep_alive(true);
    }
    Result result;
    try {
        result = drive(clients, options, [&](int thread, std::uint64_t n) {
            const std::string body = R"({"date":"2026-03-02","description":"Order","lines":[{"account":"1000","debit":")" +
                                     std::to_string(1 + n % 1000) + R"(.00"},{"account":"4000","credit":")" +
                                     std::to_string(1 + n % 1000) + R"(.00"}]})";
            const httplib::Headers headers{{"Idempotency-Key", keyFor(thread, n)}};
            const auto response =
                connections[static_cast<std::size_t>(thread)]->Post("/v1/entries", headers, body, "application/json");
            if (!response || response->status != 201) {
                throw std::runtime_error("POST /v1/entries failed: " +
                                         (response ? std::to_string(response->status) + " " + response->body
                                                   : httplib::to_string(response.error())));
            }
        });
    } catch (...) {
        server.stop();
        serving.join();
        throw;
    }
    server.stop();
    serving.join();
    return result;
}
#endif

void printRow(const std::string& target, int clients, const Result& result) {
    const double perSecond = result.seconds > 0 ? static_cast<double>(result.operations) / result.seconds : 0;
    std::printf("| %-7s | %7d | %9llu | %10.0f | %9.0f | %9.0f | %10.0f | %10.0f | %6llu / %-6llu |\n", target.c_str(),
                clients, static_cast<unsigned long long>(result.operations), perSecond,
                percentileMicros(result.latenciesNs, 0.50), percentileMicros(result.latenciesNs, 0.99),
                percentileMicros(result.latenciesNs, 0.999),
                result.latenciesNs.empty() ? 0.0 : static_cast<double>(result.latenciesNs.back()) / 1000.0,
                static_cast<unsigned long long>(result.fewestPerClient),
                static_cast<unsigned long long>(result.mostPerClient));
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv) {
    const Options options = parse(argc, argv);
    std::printf("| target  | clients |  requests |  per second |  p50 (us) |  p99 (us) | p99.9 (us) |   max (us) | per client: fewest / most |\n");
    std::printf("|---------|--------:|----------:|------------:|----------:|----------:|-----------:|-----------:|:-------------------------:|\n");
    try {
        const std::vector<int> clients = options.target == "sync" ? std::vector<int>{1} : options.clients;
        for (const int n : clients) {
            // A run directory of our own, never one that already exists.
            const fs::path path =
                options.directory / ("loadgen-" + options.target + "-" + std::to_string(n) + "-" +
                                     std::to_string(Clock::now().time_since_epoch().count()));
            if (fs::exists(path)) {
                throw std::runtime_error(path.string() + " already exists");
            }
            Result result;
            if (options.target == "sync") {
                result = runSync(path, options);
            } else if (options.target == "service") {
                result = runService(path, n, options);
            } else {
#ifdef LEDGERCORE_LOADGEN_HTTP
                result = runHttp(path, n, options);
#endif
            }
            printRow(options.target, n, result);
            if (!options.keep) {
                std::error_code ignored;
                fs::remove_all(path, ignored);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "ledgercore-loadgen: " << e.what() << "\n";
        return 1;
    }
    return 0;
}

// ledgercore-server: the ledger's HTTP/JSON API over a data directory.
//
//   ledgercore-server --data-dir <path> [--currency <ISO code>]
//                     [--host <address>] [--port <n>] [--threads <n>]
//
// Prints "listening on http://<host>:<port>" to stdout once it accepts
// connections, and one line per request to stderr. SIGINT or SIGTERM
// stops it gracefully: no new connections, requests in flight complete,
// then a checkpoint. If the ledger stops serving (a write-ahead log
// failure), the server stops itself and exits 1, for a supervisor to
// restart it -- recovery is what runs at every start.
//
// Exit codes: 0 stopped by a signal, 1 a failure, 2 a usage error.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "ledgercore/domain/Currency.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/server/Api.h"
#include "ledgercore/server/Server.h"
#include "ledgercore/service/LedgerService.h"

namespace {

std::atomic<int> g_stopSignal{0};
static_assert(std::atomic<int>::is_always_lock_free, "a signal handler may only touch lock-free atomics");

extern "C" void onStopSignal(int signal) {
    g_stopSignal.store(signal);
}

struct Options {
    std::filesystem::path dataDir;
    std::string currency = "USD";
    ledgercore::server::ServerOptions server;
};

const char* const kUsage =
    "usage: ledgercore-server --data-dir <path> [--currency <ISO code>] [--host <address>] [--port <n>] "
    "[--threads <n>]\n";

int parsePositive(const std::string& flag, const std::string& text, int max, bool allowZero) {
    const bool digitsOnly = !text.empty() && text.size() <= 9 && text.find_first_not_of("0123456789") == std::string::npos;
    const int value = digitsOnly ? std::stoi(text) : -1;
    if (value < (allowZero ? 0 : 1) || value > max) {
        throw std::invalid_argument(flag + " must be a number from " + (allowZero ? "0" : "1") + " to "
                                    + std::to_string(max) + ", not '" + text + "'");
    }
    return value;
}

std::optional<Options> parseArguments(const std::vector<std::string>& args) {
    Options options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--help" || flag == "-h") {
            return std::nullopt;
        }
        if (i + 1 >= args.size()) {
            throw std::invalid_argument(flag == "--data-dir" || flag == "--currency" || flag == "--host"
                                                || flag == "--port" || flag == "--threads"
                                            ? flag + " needs a value"
                                            : "unknown option '" + flag + "'");
        }
        const std::string& value = args[++i];
        if (flag == "--data-dir") {
            options.dataDir = value;
        } else if (flag == "--currency") {
            options.currency = value;
        } else if (flag == "--host") {
            options.server.host = value;
        } else if (flag == "--port") {
            options.server.port = parsePositive(flag, value, 65535, /*allowZero=*/true);
        } else if (flag == "--threads") {
            options.server.threads = static_cast<std::size_t>(parsePositive(flag, value, 256, /*allowZero=*/false));
        } else {
            throw std::invalid_argument("unknown option '" + flag + "'");
        }
    }
    if (options.dataDir.empty()) {
        throw std::invalid_argument("--data-dir is required");
    }
    return options;
}

} // namespace

int main(int argc, char** argv) {
    std::optional<Options> options;
    try {
        options = parseArguments(std::vector<std::string>(argv + 1, argv + argc));
        if (!options) {
            std::cout << kUsage;
            return 0;
        }
    } catch (const std::exception& e) {
        std::cerr << "ledgercore-server: " << e.what() << "\n" << kUsage;
        return 2;
    }

#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);  // a client that hangs up is not a reason to die
#endif
    std::signal(SIGINT, onStopSignal);
    std::signal(SIGTERM, onStopSignal);

    try {
        std::mutex logMutex;
        options->server.log = [&logMutex](const std::string& line) {
            const std::lock_guard<std::mutex> lock(logMutex);
            std::cerr << line << '\n';
        };

        ledgercore::service::LedgerService service(
            ledgercore::persistence::DataDirectory::open(options->dataDir, ledgercore::domain::Currency(options->currency)));
        const ledgercore::server::Api api(service, options->server.log);
        ledgercore::server::Server server(api, options->server);
        const int port = server.bind();

        // Stops the server on a signal, or once the ledger stops serving.
        std::atomic<bool> finished{false};
        std::thread watcher([&] {
            while (!finished.load() && g_stopSignal.load() == 0 && service.serving()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            server.stop();
        });

        // Flushed: whoever started the server may be waiting for this line.
        std::cout << "listening on http://" << options->server.host << ":" << port << '\n' << std::flush;
        server.run();
        finished.store(true);
        watcher.join();

        if (!service.serving()) {
            std::cerr << "ledgercore-server: the ledger stopped serving after a write-ahead log failure; "
                         "restart to recover\n";
            return 1;
        }
        // Not needed for durability (the log has every change), but it
        // makes the next start replay less.
        try {
            service.checkpoint();
        } catch (const std::exception& e) {
            std::cerr << "ledgercore-server: checkpoint on shutdown failed: " << e.what() << '\n';
        }
        std::cerr << "ledgercore-server: stopped\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "ledgercore-server: " << e.what() << '\n';
        return 1;
    }
}

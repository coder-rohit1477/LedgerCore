#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "CommandExecution.h"
#include "LedgerSession.h"

#include "ledgercore/domain/Currency.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/persistence/PersistenceExceptions.h"

namespace ledgercore::cli {
namespace {

int runRepl(LedgerSession& session) {
    if (const persistence::DataDirectory* directory = session.dataDirectory()) {
        std::cout << "LedgerCore CLI -- data directory " << directory->path().u8string()
                  << "; every change is saved as it is made.\n";
        if (directory->lastChange() == 0) {
            std::cout << "No changes yet.\n";
        } else {
            std::cout << "Recovered change " << directory->lastChange() << " (" << directory->replayedChanges()
                      << " replayed from the log after the snapshot of change " << directory->lastCheckpoint()
                      << ").\n";
        }
        std::cout << "Commands: account, post, reverse, trial-balance, balance-sheet, income-statement, formula, computed, "
                     "close, period, journal, save, checkpoint.\n";
    } else {
        std::cout << "LedgerCore CLI -- in-memory session; state is lost when this process exits unless you "
                     "'save' it first.\n";
        std::cout << "Commands: account, post, reverse, trial-balance, balance-sheet, income-statement, formula, computed, "
                     "close, period, journal, save, load.\n";
    }
    std::cout << "Type 'exit' or 'quit' to leave, or send EOF (Ctrl-D).\n";

    std::string line;
    while (true) {
        std::cout << "ledgercore> " << std::flush;
        if (!std::getline(std::cin, line)) {
            std::cout << "\n";
            return 0;
        }
        const std::optional<int> stop = runOneLine(line, session, std::cout, std::cerr, /*exitOnFailure=*/false);
        if (stop.has_value()) {
            return *stop;
        }
    }
}

int runScript(const std::string& path, LedgerSession& session) {
    std::ifstream in(path);
    if (!in.is_open()) {
        std::cerr << "error: cannot open script file: " << path << "\n";
        return 1;
    }

    std::string line;
    while (std::getline(in, line)) {
        const std::optional<int> stop = runOneLine(line, session, std::cout, std::cerr, /*exitOnFailure=*/true);
        if (stop.has_value()) {
            return *stop;
        }
    }
    return 0;
}

struct Options {
    std::optional<std::string> script;
    std::optional<std::string> dataDirectory;
};

// [--data-dir <dir>] [--script <path>], in either order; nullopt for
// anything else.
std::optional<Options> parseOptions(const std::vector<std::string>& args) {
    Options options;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        if (i + 1 >= args.size()) {
            return std::nullopt;
        }
        std::optional<std::string>* target = args[i] == "--script"     ? &options.script
                                             : args[i] == "--data-dir" ? &options.dataDirectory
                                                                       : nullptr;
        if (target == nullptr || target->has_value()) {
            return std::nullopt;
        }
        *target = args[i + 1];
    }
    return options;
}

// A session for options: in memory, or recovered from a data directory.
// Reports why a data directory cannot be opened and returns nullptr.
std::unique_ptr<LedgerSession> openSession(const Options& options) {
    const domain::Currency currency("USD");
    if (!options.dataDirectory) {
        return std::make_unique<LedgerSession>(currency);
    }
    try {
        std::unique_ptr<persistence::DataDirectory> directory =
            persistence::DataDirectory::open(std::filesystem::path(*options.dataDirectory), currency);
        if (directory->discardedTailBytes() > 0) {
            std::cerr << "note: removed an incomplete final change (" << directory->discardedTailBytes()
                      << " bytes) from the write-ahead log: it was never reported as saved\n";
        }
        return std::make_unique<LedgerSession>(std::move(directory));
    } catch (const persistence::PersistenceException& e) {
        std::cerr << "error: cannot open data directory: " << e.what() << "\n";
        return nullptr;
    }
}

} // namespace
} // namespace ledgercore::cli

#ifndef LEDGERCORE_VERSION
#error "LEDGERCORE_VERSION must be defined by CMake (the project() version)"
#endif

int main(int argc, char** argv) {
    try {
        // Handled before any session exists: prints only the version, so
        // scripts can consume the output directly.
        if (argc == 2 && std::string(argv[1]) == "--version") {
            std::cout << LEDGERCORE_VERSION << "\n";
            return 0;
        }

        const std::optional<ledgercore::cli::Options> options =
            ledgercore::cli::parseOptions(std::vector<std::string>(argv + 1, argv + argc));
        if (!options) {
            std::cerr << "usage: ledgercore [--data-dir <dir>] [--script <path>] | --version\n";
            return 1;
        }

        const std::unique_ptr<ledgercore::cli::LedgerSession> session = ledgercore::cli::openSession(*options);
        if (!session) {
            return 1;
        }
        return options->script ? ledgercore::cli::runScript(*options->script, *session)
                               : ledgercore::cli::runRepl(*session);
    } catch (const std::exception& e) {
        std::cerr << "internal error: " << e.what() << "\n";
        return 3;
    } catch (...) {
        std::cerr << "internal error: unknown exception\n";
        return 3;
    }
}

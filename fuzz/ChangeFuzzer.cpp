// libFuzzer target: arbitrary bytes as a sequence of write-ahead log
// change records (see ChangeRecord.h), separated by NUL bytes, applied in
// order to one in-memory session.
//
// Contract checked for every input -- what recovering a data directory
// relies on:
//   - applying a record either succeeds or throws one of applyChange()'s
//     documented exceptions (persistence::PersistenceException or a
//     ledgercore::LedgerException); anything else escaping is a crash;
//   - a rejected record changes nothing (the snapshot is unchanged);
//   - replay is exact: applying only the accepted records to a fresh
//     session accepts every one and reaches the same state;
//   - that state survives a checkpoint: its snapshot reads back and is
//     written again byte-for-byte identically.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/DomainExceptions.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/persistence/PersistenceExceptions.h"

#include "ChangeRecord.h"
#include "SnapshotStream.h"

namespace {

namespace persistence = ledgercore::persistence;

// Bounds the work per input; longer inputs only repeat what shorter ones
// already explore.
constexpr std::size_t kMaxRecords = 64;

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "change fuzzer: %s\n", what);
    std::abort();
}

struct Session {
    ledgercore::domain::ChartOfAccounts chart;
    ledgercore::ledger::Ledger ledger{ledgercore::domain::Currency("USD")};
    ledgercore::computed::ComputedAccountRegistry computed;

    std::string snapshot() const {
        std::ostringstream out;
        persistence::detail::writeSnapshot(out, chart, ledger, computed);
        return out.str();
    }

    // True if the change was made.
    bool apply(const std::string& record) {
        try {
            persistence::detail::applyChange(record, chart, ledger, computed);
            return true;
        } catch (const persistence::PersistenceException&) {
            return false;
        } catch (const ledgercore::LedgerException&) {
            return false;
        }
    }
};

std::vector<std::string> splitRecords(const std::string& input) {
    std::vector<std::string> records;
    std::size_t start = 0;
    while (start <= input.size() && records.size() < kMaxRecords) {
        const std::size_t end = input.find('\0', start);
        records.push_back(input.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return records;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string input(reinterpret_cast<const char*>(data), size);

    Session live;
    std::vector<std::string> accepted;
    for (const std::string& record : splitRecords(input)) {
        const std::string before = live.snapshot();
        if (live.apply(record)) {
            accepted.push_back(record);
        } else if (live.snapshot() != before) {
            fail("a rejected change record changed the session");
        }
    }

    Session replayed;
    for (const std::string& record : accepted) {
        if (!replayed.apply(record)) {
            fail("replaying accepted change records rejected one");
        }
    }
    const std::string state = live.snapshot();
    if (replayed.snapshot() != state) {
        fail("replaying accepted change records reached a different state");
    }

    std::istringstream in(state);
    try {
        const persistence::LoadedSession reloaded = persistence::detail::readSnapshot(in);
        std::ostringstream out;
        persistence::detail::writeSnapshot(out, *reloaded.chart, *reloaded.ledger, *reloaded.computedAccounts);
        if (out.str() != state) {
            fail("the state's snapshot does not reload to the same state");
        }
    } catch (const std::exception&) {
        fail("the state's snapshot cannot be read back");
    }
    return 0;
}

// libFuzzer target: arbitrary bytes as a LedgerCore write-ahead log,
// decoded in memory.
//
// Contract checked for every input:
//   - decoding either throws WalCorruptionException or returns contents;
//     anything else escaping is reported as a crash;
//   - the outcome is deterministic;
//   - accepted contents are exactly the valid prefix: re-encoding the
//     header and records reproduces bytes [0, validLength) byte-for-byte,
//     and decoding that prefix gives the same records with nothing torn.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "ledgercore/persistence/PersistenceExceptions.h"

#include "WalFormat.h"

namespace {

namespace detail = ledgercore::persistence::detail;

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "WAL contract violated: %s\n", what);
    std::abort();
}

struct Outcome {
    bool decoded = false;
    detail::WalContents contents;
    std::string error;
};

Outcome decode(std::string_view input) {
    try {
        return Outcome{true, detail::decodeWal(input), {}};
    } catch (const ledgercore::persistence::WalCorruptionException& error) {
        return Outcome{false, {}, error.what()};
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view input(reinterpret_cast<const char*>(data), size);

    const Outcome first = decode(input);
    const Outcome second = decode(input);
    if (first.decoded != second.decoded || first.error != second.error
        || (first.decoded && (first.contents.records != second.contents.records
                              || first.contents.validLength != second.contents.validLength))) {
        fail("decoding is not deterministic");
    }
    if (!first.decoded) {
        return 0;
    }

    const detail::WalContents& contents = first.contents;
    if (contents.validLength > input.size()) {
        fail("validLength is past the end of the input");
    }
    std::string reencoded = detail::encodeWalFileHeader(contents.firstSequence);
    for (const detail::WalRecord& record : contents.records) {
        reencoded += detail::encodeWalRecord(record.sequence, record.payload);
    }
    if (reencoded != input.substr(0, contents.validLength)) {
        fail("accepted records do not re-encode to the valid prefix");
    }

    const Outcome prefix = decode(reencoded);
    if (!prefix.decoded || prefix.contents.records != contents.records
        || prefix.contents.validLength != reencoded.size()) {
        fail("the valid prefix does not decode to the same records");
    }
    return 0;
}

// Tests for the write-ahead log's binary framing (src/persistence/src/
// WalFormat.h). The properties that matter for recovery:
//   - the byte layout is exactly as documented (pinned by golden bytes
//     produced by an independent implementation, so a format change
//     cannot slip in unnoticed);
//   - a log cut off at ANY byte recovers exactly the records it fully
//     contains -- an interrupted append never loses an earlier record;
//   - ANY single-bit flip in an acknowledged record that is not the last
//     is reported as corruption, never silently dropped.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ledgercore/persistence/PersistenceExceptions.h"

#include "WalFormat.h"

namespace {

using ledgercore::persistence::WalCorruptionException;
using ledgercore::persistence::detail::crc32c;
using ledgercore::persistence::detail::decodeWal;
using ledgercore::persistence::detail::encodeWalFileHeader;
using ledgercore::persistence::detail::encodeWalRecord;
using ledgercore::persistence::detail::kMaxWalPayloadSize;
using ledgercore::persistence::detail::kWalFileHeaderSize;
using ledgercore::persistence::detail::kWalRecordHeaderSize;
using ledgercore::persistence::detail::WalContents;
using ledgercore::persistence::detail::WalRecord;

std::string fromHex(std::string_view hex) {
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<char>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
    }
    return out;
}

// A log plus what it should decode to, and where each record ends.
struct Log {
    std::string bytes;
    std::vector<WalRecord> records;
    std::vector<std::size_t> recordEnds;
};

Log buildLog(std::uint64_t firstSequence, const std::vector<std::string>& payloads) {
    Log log;
    log.bytes = encodeWalFileHeader(firstSequence);
    std::uint64_t sequence = firstSequence;
    for (const std::string& payload : payloads) {
        log.bytes += encodeWalRecord(sequence, payload);
        log.records.push_back(WalRecord{sequence, payload});
        log.recordEnds.push_back(log.bytes.size());
        ++sequence;
    }
    return log;
}

// Payloads of varied size, including empty and binary ones.
const std::vector<std::string>& samplePayloads() {
    static const std::vector<std::string> payloads{
        "ENTRY 86400000000000 \"Sale\"",
        "",
        std::string("binary\0with\nnul and newline", 27),
        std::string(300, 'x'),
        "ACCOUNT ROOT 1000 Asset \"Cash\"",
    };
    return payloads;
}

std::vector<WalRecord> firstN(const std::vector<WalRecord>& records, std::size_t n) {
    return std::vector<WalRecord>(records.begin(), records.begin() + static_cast<std::ptrdiff_t>(n));
}

// ---------------------------------------------------------------------
// CRC32C and the exact byte layout
// ---------------------------------------------------------------------

TEST(WalFormatTest, Crc32cMatchesPublishedTestVectors) {
    EXPECT_EQ(crc32c("123456789"), 0xE3069283U);              // standard check value
    EXPECT_EQ(crc32c(std::string(32, '\0')), 0x8A9136AAU);    // RFC 3720 B.4
    EXPECT_EQ(crc32c(std::string(32, '\xFF')), 0x62A8AB43U);  // RFC 3720 B.4
    EXPECT_EQ(crc32c(""), 0U);
}

TEST(WalFormatTest, Crc32cCanContinueAcrossPieces) {
    EXPECT_EQ(crc32c("6789", crc32c("12345")), crc32c("123456789"));
}

TEST(WalFormatTest, EncodingMatchesGoldenBytesFromAnIndependentImplementation) {
    // Produced by a separate Python implementation of the documented
    // layout; if these change, existing logs would no longer read.
    EXPECT_EQ(encodeWalFileHeader(1), fromHex("4c4357414c0000010100000000000000d8e57c72"));
    EXPECT_EQ(encodeWalRecord(1, "abc"), fromHex("2425f988030000000100000000000000b73f4b36616263"));
    EXPECT_EQ(encodeWalRecord(7, ""), fromHex("7ab625d400000000070000000000000000000000"));
}

TEST(WalFormatTest, EncodedSizesAreAsDocumented) {
    EXPECT_EQ(encodeWalFileHeader(42).size(), kWalFileHeaderSize);
    EXPECT_EQ(encodeWalRecord(42, "").size(), kWalRecordHeaderSize);
    EXPECT_EQ(encodeWalRecord(42, "hello").size(), kWalRecordHeaderSize + 5);
}

TEST(WalFormatTest, EncodingRejectsInvalidArguments) {
    EXPECT_THROW(encodeWalFileHeader(0), std::invalid_argument);
    EXPECT_THROW(encodeWalRecord(0, "x"), std::invalid_argument);
    EXPECT_THROW(encodeWalRecord(1, std::string(kMaxWalPayloadSize + 1, 'x')), std::invalid_argument);
}

// ---------------------------------------------------------------------
// Round trips
// ---------------------------------------------------------------------

TEST(WalFormatTest, HeaderOnlyLogHasNoRecords) {
    const WalContents contents = decodeWal(encodeWalFileHeader(5));
    EXPECT_EQ(contents.firstSequence, 5u);
    EXPECT_TRUE(contents.records.empty());
    EXPECT_EQ(contents.validLength, kWalFileHeaderSize);
    EXPECT_EQ(contents.nextSequence(), 5u);
}

TEST(WalFormatTest, RecordsRoundTripExactly) {
    const Log log = buildLog(10, samplePayloads());
    const WalContents contents = decodeWal(log.bytes);
    EXPECT_EQ(contents.firstSequence, 10u);
    EXPECT_EQ(contents.records, log.records);
    EXPECT_EQ(contents.validLength, log.bytes.size());
    EXPECT_EQ(contents.nextSequence(), 10u + samplePayloads().size());
}

TEST(WalFormatTest, AMaximumSizePayloadRoundTrips) {
    const std::string payload(kMaxWalPayloadSize, 'm');
    const Log log = buildLog(1, {payload, "after"});
    const WalContents contents = decodeWal(log.bytes);
    ASSERT_EQ(contents.records.size(), 2u);
    EXPECT_EQ(contents.records[0].payload.size(), kMaxWalPayloadSize);
    EXPECT_EQ(contents.records[1].payload, "after");
}

TEST(WalFormatTest, ATruncatedLogCanBeExtendedFromValidLength) {
    // What a writer does after recovery: cut the torn tail, keep appending.
    Log log = buildLog(1, samplePayloads());
    const std::string torn = log.bytes.substr(0, log.bytes.size() - 3);
    const WalContents recovered = decodeWal(torn);

    const std::string resumed =
        torn.substr(0, recovered.validLength) + encodeWalRecord(recovered.nextSequence(), "resumed");
    const WalContents contents = decodeWal(resumed);

    std::vector<WalRecord> expected = firstN(log.records, log.records.size() - 1);
    expected.push_back(WalRecord{recovered.nextSequence(), "resumed"});
    EXPECT_EQ(contents.records, expected);
}

// ---------------------------------------------------------------------
// File header damage is always an error
// ---------------------------------------------------------------------

TEST(WalFormatTest, MissingOrTruncatedFileHeaderIsCorruption) {
    EXPECT_THROW(decodeWal(""), WalCorruptionException);
    const std::string header = encodeWalFileHeader(1);
    for (std::size_t length = 0; length < header.size(); ++length) {
        EXPECT_THROW(decodeWal(header.substr(0, length)), WalCorruptionException) << "length " << length;
    }
}

TEST(WalFormatTest, EveryBitFlipInTheFileHeaderIsCorruption) {
    const Log log = buildLog(3, {"a", "b"});
    for (std::size_t bit = 0; bit < kWalFileHeaderSize * 8; ++bit) {
        std::string damaged = log.bytes;
        damaged[bit / 8] = static_cast<char>(damaged[bit / 8] ^ (1 << (bit % 8)));
        EXPECT_THROW(decodeWal(damaged), WalCorruptionException) << "bit " << bit;
    }
}

TEST(WalFormatTest, AFileHeaderWithFirstSequenceZeroIsCorruption) {
    // Well-formed apart from the value, so the checksum is valid.
    std::string header = std::string("LCWAL\0\0\1", 8) + std::string(8, '\0');
    const std::uint32_t crc = crc32c(header);
    for (int shift = 0; shift < 32; shift += 8) {
        header.push_back(static_cast<char>((crc >> static_cast<unsigned>(shift)) & 0xFFU));
    }
    EXPECT_THROW(decodeWal(header), WalCorruptionException);
}

// ---------------------------------------------------------------------
// Sequence numbers
// ---------------------------------------------------------------------

TEST(WalFormatTest, OutOfOrderSequenceNumbersAreCorruption) {
    const std::string header = encodeWalFileHeader(5);
    EXPECT_THROW(decodeWal(header + encodeWalRecord(4, "a")), WalCorruptionException);  // before first
    EXPECT_THROW(decodeWal(header + encodeWalRecord(6, "a")), WalCorruptionException);  // skips 5
    EXPECT_THROW(decodeWal(header + encodeWalRecord(5, "a") + encodeWalRecord(7, "b")),
                 WalCorruptionException);  // gap
    EXPECT_THROW(decodeWal(header + encodeWalRecord(5, "a") + encodeWalRecord(5, "b")),
                 WalCorruptionException);  // repeat
}

TEST(WalFormatTest, SequenceNumbersMayReachTheMaximumButNotWrap) {
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    const std::string upToMax = encodeWalFileHeader(kMax - 1) + encodeWalRecord(kMax - 1, "a") + encodeWalRecord(kMax, "b");
    EXPECT_EQ(decodeWal(upToMax).records.size(), 2u);
    EXPECT_THROW(decodeWal(upToMax + encodeWalRecord(1, "wrapped")), WalCorruptionException);
}

// ---------------------------------------------------------------------
// Torn tails: an interrupted append never costs an earlier record
// ---------------------------------------------------------------------

TEST(WalFormatTest, EveryTruncationRecoversExactlyTheCompleteRecords) {
    const Log log = buildLog(1, samplePayloads());
    for (std::size_t length = kWalFileHeaderSize; length <= log.bytes.size(); ++length) {
        std::size_t complete = 0;
        std::size_t validLength = kWalFileHeaderSize;
        while (complete < log.recordEnds.size() && log.recordEnds[complete] <= length) {
            validLength = log.recordEnds[complete];
            ++complete;
        }

        const WalContents contents = decodeWal(std::string_view(log.bytes).substr(0, length));

        EXPECT_EQ(contents.records, firstN(log.records, complete)) << "length " << length;
        EXPECT_EQ(contents.validLength, validLength) << "length " << length;
    }
}

TEST(WalFormatTest, ZeroFillAfterAnyTruncationNeverLosesOrInventsARecord) {
    // A crash can leave the file extended with zeros the filesystem
    // allocated but the interrupted append never wrote. Those zeros may
    // even complete the interrupted record, when its missing bytes really
    // were zero (an empty payload's header ends in zero bytes): it is then
    // recovered, which is correct -- it passes both checksums and is
    // exactly what was written. So the property is: the result is the
    // written records up to some point, never fewer than the truncated
    // log alone yields, and never a record that was not written.
    const Log log = buildLog(1, samplePayloads());
    for (std::size_t length = kWalFileHeaderSize; length <= log.bytes.size(); ++length) {
        const std::size_t withoutFill = decodeWal(std::string_view(log.bytes).substr(0, length)).records.size();
        for (const std::size_t zeros : {std::size_t{1}, std::size_t{19}, std::size_t{20}, std::size_t{21}, std::size_t{4096}}) {
            const WalContents contents = decodeWal(log.bytes.substr(0, length) + std::string(zeros, '\0'));
            const std::size_t recovered = contents.records.size();
            ASSERT_GE(recovered, withoutFill) << "length " << length << ", zeros " << zeros;
            ASSERT_LE(recovered, log.records.size()) << "length " << length << ", zeros " << zeros;
            EXPECT_EQ(contents.records, firstN(log.records, recovered)) << "length " << length << ", zeros " << zeros;
            EXPECT_EQ(contents.validLength, recovered == 0 ? kWalFileHeaderSize : log.recordEnds[recovered - 1])
                << "length " << length << ", zeros " << zeros;
        }
    }
}

TEST(WalFormatTest, ZeroFillCompletingAnEmptyPayloadRecordRecoversIt) {
    // The case above, pinned: cut an empty-payload record just before its
    // all-zero payload-checksum field; zero fill restores it exactly.
    const Log log = buildLog(1, {"first", ""});
    const std::string truncated = log.bytes.substr(0, log.bytes.size() - 4);
    EXPECT_EQ(decodeWal(truncated).records.size(), 1u);
    EXPECT_EQ(decodeWal(truncated + std::string(4, '\0')).records, log.records);
}

TEST(WalFormatTest, TrailingGarbageShorterThanAHeaderIsATornTail) {
    const Log log = buildLog(1, {"a", "b"});
    const WalContents contents = decodeWal(log.bytes + "\x7Fgarbage");
    EXPECT_EQ(contents.records, log.records);
    EXPECT_EQ(contents.validLength, log.bytes.size());
}

// ---------------------------------------------------------------------
// Corruption of acknowledged records is never silently dropped
// ---------------------------------------------------------------------

TEST(WalFormatTest, EveryBitFlipBeforeTheLastRecordIsCorruption) {
    const Log log = buildLog(1, samplePayloads());
    const std::size_t lastRecordStart = log.recordEnds[log.recordEnds.size() - 2];
    for (std::size_t bit = kWalFileHeaderSize * 8; bit < lastRecordStart * 8; ++bit) {
        std::string damaged = log.bytes;
        damaged[bit / 8] = static_cast<char>(damaged[bit / 8] ^ (1 << (bit % 8)));
        EXPECT_THROW(decodeWal(damaged), WalCorruptionException) << "bit " << bit;
    }
}

TEST(WalFormatTest, ABitFlipInTheLastRecordIsCorruptionOrDropsOnlyThatRecord) {
    // Damage to the final record's payload is indistinguishable from an
    // interrupted final append, so dropping it is allowed -- but nothing
    // else may be lost, and a damaged record is never returned.
    const Log log = buildLog(1, samplePayloads());
    const std::size_t lastRecordStart = log.recordEnds[log.recordEnds.size() - 2];
    for (std::size_t bit = lastRecordStart * 8; bit < log.bytes.size() * 8; ++bit) {
        std::string damaged = log.bytes;
        damaged[bit / 8] = static_cast<char>(damaged[bit / 8] ^ (1 << (bit % 8)));
        try {
            const WalContents contents = decodeWal(damaged);
            EXPECT_EQ(contents.records, firstN(log.records, log.records.size() - 1)) << "bit " << bit;
            EXPECT_EQ(contents.validLength, lastRecordStart) << "bit " << bit;
        } catch (const WalCorruptionException&) {
            // also acceptable
        }
    }
}

TEST(WalFormatTest, ADamagedLengthMidLogIsCorruptionNotATornTail) {
    // The case the separate header checksum exists for: a length field
    // that now points past end-of-file must not pass for a torn tail and
    // take every later, acknowledged record with it.
    const Log log = buildLog(1, {"first", "second", "third"});
    std::string damaged = log.bytes;
    const std::size_t lengthHighByte = kWalFileHeaderSize + 4 + 3;
    damaged[lengthHighByte] = static_cast<char>(damaged[lengthHighByte] ^ 0x01);
    EXPECT_THROW(decodeWal(damaged), WalCorruptionException);
}

TEST(WalFormatTest, NonzeroDataAfterADamagedRecordHeaderIsCorruption) {
    const Log log = buildLog(1, {"first"});
    // 20 bytes that fail the header checksum, followed by nonzero data.
    const std::string garbage = std::string(kWalRecordHeaderSize, '\x55') + "more";
    EXPECT_THROW(decodeWal(log.bytes + garbage), WalCorruptionException);
}

TEST(WalFormatTest, CorruptionMessageNamesTheByteOffset) {
    const Log log = buildLog(1, {"first", "second"});
    std::string damaged = log.bytes;
    damaged[log.recordEnds[0] - 1] = static_cast<char>(damaged[log.recordEnds[0] - 1] ^ 0x01);
    try {
        decodeWal(damaged);
        FAIL() << "expected WalCorruptionException";
    } catch (const WalCorruptionException& error) {
        EXPECT_NE(std::string(error.what()).find("at byte " + std::to_string(kWalFileHeaderSize)), std::string::npos)
            << error.what();
    }
}

} // namespace

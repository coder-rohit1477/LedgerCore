#include "WalFormat.h"

#include <array>
#include <limits>
#include <stdexcept>
#include <string>

#include "ledgercore/persistence/PersistenceExceptions.h"

namespace ledgercore::persistence::detail {

namespace {

constexpr std::string_view kMagic{"LCWAL\0\0\1", 8};

// Reflected CRC32C polynomial (Castagnoli, 0x1EDC6F41 bit-reversed).
constexpr std::uint32_t kCrc32cPolynomial = 0x82F63B78U;

constexpr std::array<std::uint32_t, 256> makeCrc32cTable() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0 ? (crc >> 1U) ^ kCrc32cPolynomial : crc >> 1U;
        }
        table[i] = crc;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> kCrc32cTable = makeCrc32cTable();

void appendU32(std::string& out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<char>((value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

void appendU64(std::string& out, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<char>((value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

// Callers guarantee bytes holds at least offset + 4 (or + 8) bytes.
std::uint32_t readU32(std::string_view bytes, std::size_t offset) noexcept {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + i])) << (8U * i);
    }
    return value;
}

std::uint64_t readU64(std::string_view bytes, std::size_t offset) noexcept {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i])) << (8U * i);
    }
    return value;
}

bool allZero(std::string_view bytes) noexcept {
    for (const char byte : bytes) {
        if (byte != '\0') {
            return false;
        }
    }
    return true;
}

[[noreturn]] void corrupt(const std::string& what, std::size_t offset) {
    throw WalCorruptionException("write-ahead log is corrupt at byte " + std::to_string(offset) + ": " + what);
}

} // namespace

std::uint32_t crc32c(std::string_view data, std::uint32_t crc) noexcept {
    crc = ~crc;
    for (const char byte : data) {
        crc = kCrc32cTable[(crc ^ static_cast<unsigned char>(byte)) & 0xFFU] ^ (crc >> 8U);
    }
    return ~crc;
}

std::string encodeWalFileHeader(std::uint64_t firstSequence) {
    if (firstSequence == 0) {
        throw std::invalid_argument("a write-ahead log's first sequence number must be at least 1");
    }
    std::string out(kMagic);
    appendU64(out, firstSequence);
    appendU32(out, crc32c(out));
    return out;
}

std::string encodeWalRecord(std::uint64_t sequence, std::string_view payload) {
    if (sequence == 0) {
        throw std::invalid_argument("a write-ahead log record's sequence number must be at least 1");
    }
    if (payload.size() > kMaxWalPayloadSize) {
        throw std::invalid_argument("a write-ahead log record's payload may be at most "
                                    + std::to_string(kMaxWalPayloadSize) + " bytes");
    }

    std::string checked;  // the 16 header bytes covered by headerCrc
    appendU32(checked, static_cast<std::uint32_t>(payload.size()));
    appendU64(checked, sequence);
    appendU32(checked, crc32c(payload));

    std::string out;
    out.reserve(kWalRecordHeaderSize + payload.size());
    appendU32(out, crc32c(checked));
    out += checked;
    out += payload;
    return out;
}

WalContents decodeWal(std::string_view bytes) {
    if (bytes.size() < kWalFileHeaderSize) {
        corrupt("the file header is incomplete (" + std::to_string(bytes.size()) + " bytes)", 0);
    }
    if (bytes.substr(0, kMagic.size()) != kMagic) {
        corrupt("not a LedgerCore write-ahead log, or an unsupported format version", 0);
    }
    if (readU32(bytes, 16) != crc32c(bytes.substr(0, 16))) {
        corrupt("file header checksum mismatch", 0);
    }

    WalContents contents;
    contents.firstSequence = readU64(bytes, 8);
    if (contents.firstSequence == 0) {
        corrupt("first sequence number is 0", 8);
    }

    std::uint64_t expectedSequence = contents.firstSequence;
    bool sequenceExhausted = false;
    std::size_t offset = kWalFileHeaderSize;

    while (offset < bytes.size()) {
        const std::string_view rest = bytes.substr(offset);
        if (rest.size() < kWalRecordHeaderSize) {
            break;  // torn: an interrupted append wrote only part of a header
        }

        if (readU32(rest, 0) != crc32c(rest.substr(4, 16))) {
            if (allZero(rest.substr(kWalRecordHeaderSize))) {
                break;  // torn: a partial header followed by zero fill
            }
            corrupt("record header checksum mismatch, with data after it", offset);
        }

        // The header checksum passed, so these are what the writer wrote.
        const std::uint32_t payloadLength = readU32(rest, 4);
        const std::uint64_t sequence = readU64(rest, 8);
        const std::uint32_t payloadCrc = readU32(rest, 16);
        if (payloadLength > kMaxWalPayloadSize) {
            corrupt("record payload length " + std::to_string(payloadLength) + " exceeds the maximum", offset);
        }
        if (sequenceExhausted || sequence != expectedSequence) {
            corrupt("expected sequence number " + std::to_string(expectedSequence) + ", found "
                        + std::to_string(sequence),
                    offset);
        }

        if (rest.size() - kWalRecordHeaderSize < payloadLength) {
            break;  // torn: the payload was only partly written
        }
        const std::string_view payload = rest.substr(kWalRecordHeaderSize, payloadLength);
        if (crc32c(payload) != payloadCrc) {
            if (allZero(rest.substr(kWalRecordHeaderSize + payloadLength))) {
                break;  // torn: the last record's payload was only partly written
            }
            corrupt("record payload checksum mismatch, with data after it", offset);
        }

        contents.records.push_back(WalRecord{sequence, std::string(payload)});
        offset += kWalRecordHeaderSize + payloadLength;
        if (expectedSequence == std::numeric_limits<std::uint64_t>::max()) {
            sequenceExhausted = true;
        } else {
            ++expectedSequence;
        }
    }

    contents.validLength = offset;
    return contents;
}

} // namespace ledgercore::persistence::detail

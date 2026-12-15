#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ledgercore::persistence::detail {

// Binary framing for LedgerCore's write-ahead log (WAL): pure encoding and
// decoding over bytes. File handling, and what a record's payload means,
// live elsewhere; here a payload is opaque bytes.
//
// Layout (all integers little-endian):
//
//   file header (20 bytes)
//     magic            8 bytes  "LCWAL\0\0\1" (format version 1)
//     firstSequence    u64      sequence number of the first record, >= 1
//     headerCrc        u32      CRC32C of the 16 bytes above
//
//   record (20-byte header, then the payload), repeated
//     headerCrc        u32      CRC32C of the next 16 bytes
//     payloadLength    u32      <= kMaxWalPayloadSize
//     sequence         u64      firstSequence, then +1 per record
//     payloadCrc       u32      CRC32C of the payload
//     payload          payloadLength bytes
//
// Why two checksums per record: recovery must tell a torn write (the last
// append, interrupted by a crash before it was acknowledged -- safe to
// drop) from corruption of acknowledged data (must never be dropped
// silently). With one checksum over everything, a damaged length field in
// the middle of the log could point past end-of-file and pass for a torn
// tail, discarding every acknowledged record after it. A separately
// checksummed header makes the length trustworthy before it is used.
//
// Decoding rules, applied at the first record that does not validate (the
// model: an interrupted append leaves a prefix of the record, possibly
// followed by zero bytes the filesystem allocated but never wrote):
//
//   fewer bytes left than a record header          -> torn tail
//   header CRC fails, all bytes after it are zero  -> torn tail
//   header CRC fails, anything nonzero follows     -> corruption
//   header valid, payload extends past end of data -> torn tail
//   payload CRC fails, all bytes after it are zero -> torn tail
//   payload CRC fails, anything nonzero follows    -> corruption
//   header valid but length > max or wrong seq     -> corruption
//
// A torn tail ends decoding: everything before it is returned, and
// validLength marks where it starts (a writer must truncate there before
// appending). Corruption throws WalCorruptionException. Two consequences
// of the model are inherent, and shared with other write-ahead logs:
//   - damage to the payload of the *last* record looks exactly like an
//     interrupted final append, so it is dropped as a torn tail;
//   - an append the crash interrupted before it was acknowledged may still
//     be recovered, if its bytes reached the disk (or zero fill happens to
//     complete it exactly): the caller never saw it succeed, but it is a
//     genuine, fully checksummed record. Callers must therefore treat an
//     unacknowledged change as having an unknown outcome, not as failed.

inline constexpr std::size_t kWalFileHeaderSize = 20;
inline constexpr std::size_t kWalRecordHeaderSize = 20;
inline constexpr std::size_t kMaxWalPayloadSize = std::size_t{16} * 1024 * 1024;

// CRC32C (Castagnoli), as used by iSCSI, ext4, and LevelDB. Pass a previous
// result as crc to continue a checksum across several pieces.
std::uint32_t crc32c(std::string_view data, std::uint32_t crc = 0) noexcept;

// Throws std::invalid_argument if firstSequence is 0.
std::string encodeWalFileHeader(std::uint64_t firstSequence);

// Throws std::invalid_argument if sequence is 0 or payload is larger than
// kMaxWalPayloadSize.
std::string encodeWalRecord(std::uint64_t sequence, std::string_view payload);

struct WalRecord {
    std::uint64_t sequence = 0;
    std::string payload;

    bool operator==(const WalRecord& other) const { return sequence == other.sequence && payload == other.payload; }
};

struct WalContents {
    std::uint64_t firstSequence = 0;
    std::vector<WalRecord> records;
    // Bytes [0, validLength) are the header and every returned record;
    // anything after is a torn tail.
    std::size_t validLength = 0;

    // The sequence number the next appended record must carry.
    std::uint64_t nextSequence() const noexcept { return firstSequence + records.size(); }
};

// Throws WalCorruptionException for a missing, damaged, or unsupported file
// header, or for corruption as defined above.
WalContents decodeWal(std::string_view bytes);

} // namespace ledgercore::persistence::detail

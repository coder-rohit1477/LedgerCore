#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

#include "PlatformFile.h"
#include "WalFormat.h"

namespace ledgercore::persistence::detail {

struct RecoveredWal;
RecoveredWal openWal(const std::filesystem::path& path);

// A write-ahead log file: records (see WalFormat.h) appended durably, one
// at a time, by a single writer.
//
// Guarantees:
//   - append() returns only once its record is on stable storage, so an
//     acknowledged record survives a process crash or power loss;
//   - openWal() recovers every acknowledged record, discards a torn tail
//     (an append interrupted by a crash, never acknowledged), and makes
//     that discard durable before anything new is appended after it;
//   - corruption of acknowledged data is never repaired or discarded:
//     openWal() throws WalCorruptionException and leaves the file as is;
//   - one writer at a time: the file is held exclusively while open.
//
// After any failed write or sync, the log refuses further appends until it
// is reopened. A failed fsync() must never be retried: on Linux the
// kernel may already have dropped the unwritten pages and marked them
// clean, so a retry can report success for data that was lost (the
// PostgreSQL "fsyncgate" problem). Reopening reads what is actually on
// disk instead of guessing.
class WriteAheadLog {
public:
    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;
    WriteAheadLog(WriteAheadLog&&) = delete;
    WriteAheadLog& operator=(WriteAheadLog&&) = delete;
    ~WriteAheadLog() = default;

    // Appends payload as the next record and returns its sequence number,
    // once the record is durable. Throws PersistenceException if payload
    // exceeds kMaxWalPayloadSize (the log stays usable), if the log is
    // unusable after an earlier failure, or if the write or sync fails --
    // after which the log is unusable and must be reopened; the record may
    // or may not have reached the disk, so its outcome is unknown.
    std::uint64_t append(std::string_view payload);

    // The sequence number the next append() will return.
    std::uint64_t nextSequence() const noexcept { return nextSequence_; }

    // Whether an earlier write or sync failed; append() then always throws.
    bool isBroken() const noexcept { return broken_; }

private:
    friend RecoveredWal openWal(const std::filesystem::path& path);

    WriteAheadLog(std::unique_ptr<LockedFile> file, std::uint64_t endOffset, std::uint64_t nextSequence,
                  bool sequenceExhausted);

    std::unique_ptr<LockedFile> file_;
    std::uint64_t endOffset_;
    std::uint64_t nextSequence_;
    bool sequenceExhausted_;
    bool broken_ = false;
};

struct RecoveredWal {
    std::unique_ptr<WriteAheadLog> log;  // ready to append after the recovered records
    std::uint64_t firstSequence = 0;
    std::vector<WalRecord> records;      // every record recovered, in order
    std::size_t discardedTailBytes = 0;  // size of the torn tail removed, if any
};

// Creates a new, empty log at path whose first record will carry
// firstSequence (>= 1), durably: written to <path>.tmp, synced, then
// renamed into place, so a crash never leaves a partial header at path.
// Throws PersistenceException if path already exists (it is never
// replaced) or on any I/O failure. Not safe against a concurrent creator
// of the same path.
void createWal(const std::filesystem::path& path, std::uint64_t firstSequence);

// Opens and recovers the log at path, holding it exclusively. Throws
// WalCorruptionException (file untouched) for damage that cannot be a torn
// tail, and PersistenceException if path is missing, held by another
// writer, or cannot be read, truncated, or synced.
RecoveredWal openWal(const std::filesystem::path& path);

} // namespace ledgercore::persistence::detail

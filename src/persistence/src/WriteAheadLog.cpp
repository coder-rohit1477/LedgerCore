#include "WriteAheadLog.h"

#include <limits>
#include <ostream>
#include <string>
#include <system_error>
#include <utility>

#include "ledgercore/persistence/PersistenceExceptions.h"

#include "DurableFile.h"

namespace ledgercore::persistence::detail {

WriteAheadLog::WriteAheadLog(std::unique_ptr<LockedFile> file, std::uint64_t endOffset, std::uint64_t nextSequence,
                             bool sequenceExhausted)
    : file_(std::move(file)),
      endOffset_(endOffset),
      nextSequence_(nextSequence),
      sequenceExhausted_(sequenceExhausted) {}

std::uint64_t WriteAheadLog::append(std::string_view payload) {
    const std::uint64_t sequence = write(payload);
    sync();
    return sequence;
}

std::uint64_t WriteAheadLog::write(std::string_view payload) {
    return writeAll({payload});
}

std::uint64_t WriteAheadLog::writeAll(const std::vector<std::string_view>& payloads) {
    if (isBroken()) {
        throw PersistenceException("write-ahead log " + file_->path().u8string()
                                   + " is unusable after an earlier write failure; reopen it to recover");
    }
    for (const std::string_view payload : payloads) {
        if (payload.size() > kMaxWalPayloadSize) {
            throw PersistenceException("write-ahead log record of " + std::to_string(payload.size())
                                       + " bytes exceeds the maximum of " + std::to_string(kMaxWalPayloadSize));
        }
    }
    // Sequence numbers nextSequence_ .. nextSequence_ + n - 1 must exist.
    const std::uint64_t count = payloads.size();
    if (count == 0) {
        return nextSequence_;
    }
    if (sequenceExhausted_ || count - 1 > std::numeric_limits<std::uint64_t>::max() - nextSequence_) {
        throw PersistenceException("write-ahead log " + file_->path().u8string()
                                   + " has used every sequence number");
    }

    // Encoding can only fail by allocation, before anything is written,
    // so the log stays usable in that case.
    std::string records;
    for (std::uint64_t i = 0; i < count; ++i) {
        records += encodeWalRecord(nextSequence_ + i, payloads[static_cast<std::size_t>(i)]);
    }

    try {
        file_->writeAt(endOffset_, records);
    } catch (...) {
        // Some, all, or none of the records may be on disk. Reopening
        // recovers the truth.
        broken_.store(true, std::memory_order_release);
        throw;
    }

    endOffset_ += records.size();
    const std::uint64_t first = nextSequence_;
    const std::uint64_t last = first + (count - 1);
    if (last == std::numeric_limits<std::uint64_t>::max()) {
        sequenceExhausted_ = true;
    } else {
        nextSequence_ = last + 1;
    }
    return first;
}

void WriteAheadLog::sync() {
    if (isBroken()) {
        throw PersistenceException("write-ahead log " + file_->path().u8string()
                                   + " is unusable after an earlier write failure; reopen it to recover");
    }
    try {
        file_->sync();
    } catch (...) {
        // Never retry the sync (see the class comment): the kernel may
        // already have dropped what it failed to write.
        broken_.store(true, std::memory_order_release);
        throw;
    }
}

void createWal(const std::filesystem::path& path, std::uint64_t firstSequence) {
    if (firstSequence == 0) {
        throw PersistenceException("a write-ahead log's first sequence number must be at least 1");
    }
    std::error_code existsError;
    if (std::filesystem::exists(path, existsError) || existsError) {
        throw PersistenceException("cannot create write-ahead log " + path.u8string()
                                   + (existsError ? ": " + existsError.message() : ": it already exists"));
    }

    std::filesystem::path tempPath = path;
    tempPath += ".tmp";
    const auto removeTemp = [&tempPath]() noexcept {
        std::error_code removeError;
        std::filesystem::remove(tempPath, removeError);
    };

    {
        DurableFileWriter file(tempPath);
        try {
            std::ostream out(&file);
            out << encodeWalFileHeader(firstSequence);
            out.flush();
            if (!out) {
                throw PersistenceException("failed writing write-ahead log header to " + tempPath.u8string() + ": "
                                           + file.errorMessage());
            }
            file.commit();
        } catch (...) {
            file.abandon();
            removeTemp();
            throw;
        }
    }

    try {
        replaceFileDurably(tempPath, path);
    } catch (...) {
        removeTemp();
        throw;
    }
}

RecoveredWal openWal(const std::filesystem::path& path) {
    auto file = std::make_unique<LockedFile>(path);
    const std::string bytes = file->readAll();
    WalContents contents = decodeWal(bytes);  // corruption throws here, before anything is written

    RecoveredWal recovered;
    recovered.discardedTailBytes = bytes.size() - contents.validLength;
    if (recovered.discardedTailBytes > 0) {
        // Remove the torn tail, durably, before any append: a new record
        // written after leftover bytes could otherwise be misread later.
        file->truncate(contents.validLength);
        file->sync();
    }

    // decodeWal accepts a record carrying the maximum sequence number, after
    // which nextSequence() has wrapped: no further record is possible.
    const bool exhausted =
        !contents.records.empty() && contents.records.back().sequence == std::numeric_limits<std::uint64_t>::max();
    recovered.firstSequence = contents.firstSequence;
    recovered.log = std::unique_ptr<WriteAheadLog>(
        new WriteAheadLog(std::move(file), contents.validLength, contents.nextSequence(), exhausted));
    recovered.records = std::move(contents.records);
    return recovered;
}

} // namespace ledgercore::persistence::detail

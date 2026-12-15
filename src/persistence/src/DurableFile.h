#pragma once

#include <filesystem>
#include <streambuf>
#include <string>
#include <vector>

namespace ledgercore::persistence::detail {

// Crash-safe file replacement, the primitive under persistence::save().
//
// A buffered std::ofstream plus std::filesystem::rename is atomic only
// with respect to *process* crashes: flush() hands bytes to the OS page
// cache, and the rename is itself only a page-cache metadata update. After
// a power loss or kernel panic, a filesystem may persist the rename before
// the data (e.g. ext4 data=writeback, XFS), leaving path naming a
// zero-length or partially written file -- with the previous snapshot
// already gone. The fix is the standard ordering used by databases:
//
//   1. write the temporary file           (DurableFileWriter)
//   2. flush it to stable storage         (DurableFileWriter::commit)
//   3. rename it over the target          (replaceFileDurably)
//   4. flush the parent directory, so the rename itself is durable
//
// "Stable storage" means past the drive's volatile write cache where the
// platform allows it: fcntl(F_FULLFSYNC) on Apple platforms, where plain
// fsync() only reaches the drive; fsync() elsewhere on POSIX;
// FlushFileBuffers() plus MOVEFILE_WRITE_THROUGH on Windows.
//
// Writes go through the OS file handle itself rather than an ofstream, so
// the same handle that received the data is the one synced, and a write
// or sync error is reported to this caller rather than lost.

// A write-only std::streambuf over a newly created (or truncated) file.
// Not copyable or movable: it owns an OS handle.
class DurableFileWriter final : public std::streambuf {
public:
    // Creates or truncates path. Throws PersistenceException if it cannot
    // be opened (e.g. path names a directory); nothing is created then.
    explicit DurableFileWriter(const std::filesystem::path& path);

    // Closes the handle if commit() did not, without syncing. Never throws.
    ~DurableFileWriter() override;

    DurableFileWriter(const DurableFileWriter&) = delete;
    DurableFileWriter& operator=(const DurableFileWriter&) = delete;
    DurableFileWriter(DurableFileWriter&&) = delete;
    DurableFileWriter& operator=(DurableFileWriter&&) = delete;

    // Writes any buffered bytes, flushes the file to stable storage, and
    // closes it. Throws PersistenceException on any failure, including an
    // earlier write failure the stream only reported as badbit.
    void commit();

    // Closes the handle without syncing, if still open, so the file can be
    // removed (Windows cannot delete a file this writer holds open).
    // Never throws.
    void abandon() noexcept;

    // Describes the first I/O error seen, or "" if none has occurred.
    std::string errorMessage() const;

protected:
    int_type overflow(int_type ch) override;
    std::streamsize xsputn(const char* data, std::streamsize count) override;
    int sync() override;

private:
    bool writeBuffered() noexcept;
    bool writeAll(const char* data, std::size_t size) noexcept;

    std::filesystem::path path_;
    std::vector<char> buffer_;
    int errorCode_ = 0;  // first OS error (errno or GetLastError()); 0 = none
#ifdef _WIN32
    void* handle_ = nullptr;  // HANDLE; nullptr once closed
#else
    int fd_ = -1;  // -1 once closed
#endif
};

// Renames from over to (replacing any existing file there) and makes the
// rename durable. Throws PersistenceException if the rename fails -- to is
// then untouched -- or if the rename succeeded but could not be made
// durable, in which case to already holds the new contents. A filesystem
// that does not support syncing a directory is not an error.
void replaceFileDurably(const std::filesystem::path& from, const std::filesystem::path& to);

// Makes changes to directory's entries (a file created, renamed, or
// removed in it) durable: syncs the directory on POSIX (F_FULLFSYNC on
// Apple), tolerating a file system that cannot. A no-op on Windows, which
// has no directory handle to sync. Throws PersistenceException.
void syncDirectory(const std::filesystem::path& directory);

} // namespace ledgercore::persistence::detail

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace ledgercore::persistence::detail {

// The persistence layer's operating-system file primitives, in one place:
// durable syncing for both DurableFileWriter (snapshots) and LockedFile
// (the write-ahead log).

// The message for an errno (POSIX) or GetLastError() (Windows) value.
std::string describeSystemError(int errorCode);

#ifndef _WIN32
// Whether a sync error means "this filesystem or file type cannot be
// synced" rather than "the data may not have reached storage".
bool isSyncUnsupported(int errorCode) noexcept;

// Flushes fd to stable storage: fcntl(F_FULLFSYNC) on Apple platforms,
// where fsync() alone stops at the drive's volatile cache (falling back to
// fsync() where F_FULLFSYNC is unsupported), fsync() elsewhere. Returns 0
// or an errno value. Never retried by callers after a failure: see
// WriteAheadLog for why.
int fullSync(int fd) noexcept;
#endif

// An existing file opened for reading and writing, held exclusively: a
// second LockedFile on the same file -- from this process or another --
// fails while this one is open (flock() on POSIX; no sharing on Windows).
// Every operation either completes or throws PersistenceException.
// Not copyable or movable: it owns an OS handle and a lock.
class LockedFile {
public:
    // Throws PersistenceException if path does not exist, cannot be
    // opened, or is already held by another LockedFile.
    explicit LockedFile(const std::filesystem::path& path);
    ~LockedFile();

    LockedFile(const LockedFile&) = delete;
    LockedFile& operator=(const LockedFile&) = delete;
    LockedFile(LockedFile&&) = delete;
    LockedFile& operator=(LockedFile&&) = delete;

    // The whole file's contents.
    std::string readAll() const;

    // Sets the file's size (discarding everything past size).
    void truncate(std::uint64_t size);

    // Writes all of data starting at offset, independent of any file
    // position.
    void writeAt(std::uint64_t offset, std::string_view data);

    // Flushes the file's data and size to stable storage.
    void sync();

    const std::filesystem::path& path() const noexcept { return path_; }

private:
    [[noreturn]] void fail(const std::string& operation, int errorCode) const;

    std::filesystem::path path_;
#ifdef _WIN32
    void* handle_ = nullptr;  // HANDLE
#else
    int fd_ = -1;
#endif
};

// Fault injection for tests: a sync failure is the one I/O failure a test
// cannot make the operating system produce, yet the write-ahead log's
// handling of it is what keeps acknowledged changes safe (it must never
// retry). While a SyncFailureForTesting is alive, the next `count`
// LockedFile::sync() calls in this process fail with errorCode (an errno
// value, or a GetLastError() value on Windows) instead of syncing --
// whatever was written stays in the OS cache, as after a real failure, so
// whether it reaches the disk is unknown. Every LockedFile::sync() call is
// counted, failed or not, so a test can tell whether a sync was retried.
// The cost outside tests is one atomic load per sync. Not thread-safe to
// construct or destroy while syncs are running; one at a time.
class SyncFailureForTesting {
public:
    SyncFailureForTesting(int count, int errorCode) noexcept;
    ~SyncFailureForTesting();

    SyncFailureForTesting(const SyncFailureForTesting&) = delete;
    SyncFailureForTesting& operator=(const SyncFailureForTesting&) = delete;
    SyncFailureForTesting(SyncFailureForTesting&&) = delete;
    SyncFailureForTesting& operator=(SyncFailureForTesting&&) = delete;

    // LockedFile::sync() calls made in this process so far.
    static std::uint64_t syncCalls() noexcept;
};

} // namespace ledgercore::persistence::detail

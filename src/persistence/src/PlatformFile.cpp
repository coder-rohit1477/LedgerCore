#include "PlatformFile.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <system_error>

#include "ledgercore/persistence/PersistenceExceptions.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <limits>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ledgercore::persistence::detail {

std::string describeSystemError(int errorCode) {
    return std::error_code(errorCode, std::system_category()).message();
}

namespace {

std::atomic<std::uint64_t> syncCallCount{0};
std::atomic<int> syncFailuresToInject{0};
std::atomic<int> injectedSyncError{0};

// Counts the call; returns the error to fail it with, or 0 to sync.
int takeInjectedSyncFailure() noexcept {
    syncCallCount.fetch_add(1, std::memory_order_relaxed);
    int remaining = syncFailuresToInject.load(std::memory_order_acquire);
    while (remaining > 0) {
        if (syncFailuresToInject.compare_exchange_weak(remaining, remaining - 1, std::memory_order_acq_rel)) {
            return injectedSyncError.load(std::memory_order_relaxed);
        }
    }
    return 0;
}

} // namespace

SyncFailureForTesting::SyncFailureForTesting(int count, int errorCode) noexcept {
    injectedSyncError.store(errorCode, std::memory_order_relaxed);
    syncFailuresToInject.store(count, std::memory_order_release);
}

SyncFailureForTesting::~SyncFailureForTesting() {
    syncFailuresToInject.store(0, std::memory_order_release);
}

std::uint64_t SyncFailureForTesting::syncCalls() noexcept {
    return syncCallCount.load(std::memory_order_relaxed);
}

#ifndef _WIN32

bool isSyncUnsupported(int errorCode) noexcept {
    if (errorCode == EINVAL || errorCode == ENOTSUP || errorCode == ENOTTY) {
        return true;
    }
#if EOPNOTSUPP != ENOTSUP
    if (errorCode == EOPNOTSUPP) {
        return true;
    }
#endif
    return false;
}

int fullSync(int fd) noexcept {
#ifdef __APPLE__
    if (::fcntl(fd, F_FULLFSYNC) == 0) {
        return 0;
    }
    if (!isSyncUnsupported(errno)) {
        return errno;
    }
#endif
    while (::fsync(fd) != 0) {
        if (errno != EINTR) {
            return errno;
        }
    }
    return 0;
}

#endif

void LockedFile::fail(const std::string& operation, int errorCode) const {
    throw PersistenceException("cannot " + operation + " " + path_.u8string() + ": " + describeSystemError(errorCode));
}

#ifdef _WIN32

namespace {

OVERLAPPED overlappedAt(std::uint64_t offset) noexcept {
    OVERLAPPED overlapped{};
    overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32U);
    return overlapped;
}

int lastError() noexcept {
    return static_cast<int>(::GetLastError());
}

} // namespace

LockedFile::LockedFile(const std::filesystem::path& path) : path_(path) {
    // No sharing: while this handle is open, no other open of the file
    // succeeds -- the exclusive lock.
    HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_SHARING_VIOLATION) {
            throw PersistenceException(path_.u8string() + " is in use by another writer");
        }
        fail("open", static_cast<int>(error));
    }
    handle_ = handle;
}

LockedFile::~LockedFile() {
    ::CloseHandle(static_cast<HANDLE>(handle_));
}

std::string LockedFile::readAll() const {
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(static_cast<HANDLE>(handle_), &size) == 0) {
        fail("read", lastError());
    }
    std::string contents(static_cast<std::size_t>(size.QuadPart), '\0');
    std::size_t done = 0;
    while (done < contents.size()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(contents.size() - done, std::numeric_limits<DWORD>::max()));
        OVERLAPPED overlapped = overlappedAt(done);
        DWORD read = 0;
        if (::ReadFile(static_cast<HANDLE>(handle_), contents.data() + done, chunk, &read, &overlapped) == 0) {
            fail("read", lastError());
        }
        if (read == 0) {
            contents.resize(done);  // the file shrank while being read
            break;
        }
        done += read;
    }
    return contents;
}

void LockedFile::truncate(std::uint64_t size) {
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (::SetFileInformationByHandle(static_cast<HANDLE>(handle_), FileEndOfFileInfo, &info, sizeof(info)) == 0) {
        fail("truncate", lastError());
    }
}

void LockedFile::writeAt(std::uint64_t offset, std::string_view data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(data.size() - done, std::numeric_limits<DWORD>::max()));
        OVERLAPPED overlapped = overlappedAt(offset + done);
        DWORD written = 0;
        if (::WriteFile(static_cast<HANDLE>(handle_), data.data() + done, chunk, &written, &overlapped) == 0) {
            fail("write", lastError());
        }
        if (written == 0) {
            fail("write", ERROR_WRITE_FAULT);  // no progress: never loop forever
        }
        done += written;
    }
}

void LockedFile::sync() {
    if (const int injected = takeInjectedSyncFailure(); injected != 0) {
        fail("sync", injected);
    }
    if (::FlushFileBuffers(static_cast<HANDLE>(handle_)) == 0) {
        fail("sync", lastError());
    }
}

#else

LockedFile::LockedFile(const std::filesystem::path& path) : path_(path) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        fail("open", errno);
    }
    // flock() locks conflict between separate open()s, even in one process,
    // and are released automatically if the process dies.
    int lockResult = -1;
    do {
        lockResult = ::flock(fd, LOCK_EX | LOCK_NB);
    } while (lockResult != 0 && errno == EINTR);
    if (lockResult != 0) {
        const int error = errno;
        ::close(fd);
        if (error == EWOULDBLOCK) {
            throw PersistenceException(path_.u8string() + " is in use by another writer");
        }
        fail("lock", error);
    }
    fd_ = fd;
}

LockedFile::~LockedFile() {
    ::close(fd_);  // also releases the flock
}

std::string LockedFile::readAll() const {
    struct stat info {};
    if (::fstat(fd_, &info) != 0) {
        fail("read", errno);
    }
    std::string contents(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t done = 0;
    while (done < contents.size()) {
        const ::ssize_t read = ::pread(fd_, contents.data() + done, contents.size() - done, static_cast<off_t>(done));
        if (read < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("read", errno);
        }
        if (read == 0) {
            contents.resize(done);  // the file shrank while being read
            break;
        }
        done += static_cast<std::size_t>(read);
    }
    return contents;
}

void LockedFile::truncate(std::uint64_t size) {
    while (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
        if (errno != EINTR) {
            fail("truncate", errno);
        }
    }
}

void LockedFile::writeAt(std::uint64_t offset, std::string_view data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const ::ssize_t written =
            ::pwrite(fd_, data.data() + done, data.size() - done, static_cast<off_t>(offset + done));
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("write", errno);
        }
        if (written == 0) {
            fail("write", EIO);  // no progress: never loop forever
        }
        done += static_cast<std::size_t>(written);
    }
}

void LockedFile::sync() {
    if (const int injected = takeInjectedSyncFailure(); injected != 0) {
        fail("sync", injected);
    }
    if (const int error = fullSync(fd_); error != 0) {
        fail("sync", error);
    }
}

#endif

} // namespace ledgercore::persistence::detail

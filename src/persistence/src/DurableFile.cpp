#include "DurableFile.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>

#include "ledgercore/persistence/PersistenceExceptions.h"

#include "PlatformFile.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <limits>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace ledgercore::persistence::detail {

namespace {

constexpr std::size_t kBufferSize = std::size_t{64} * 1024;

#ifdef _WIN32

int lastError() noexcept {
    return static_cast<int>(::GetLastError());
}

#else

int lastError() noexcept {
    return errno;
}

#endif

} // namespace

DurableFileWriter::DurableFileWriter(const std::filesystem::path& path) : path_(path), buffer_(kBufferSize) {
#ifdef _WIN32
    HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        throw PersistenceException("cannot open temporary file for writing: " + path.u8string() + ": "
                                   + describeSystemError(lastError()));
    }
    handle_ = handle;
#else
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        throw PersistenceException("cannot open temporary file for writing: " + path.u8string() + ": "
                                   + describeSystemError(lastError()));
    }
    fd_ = fd;
#endif
    setp(buffer_.data(), buffer_.data() + buffer_.size());
}

DurableFileWriter::~DurableFileWriter() {
    abandon();
}

std::string DurableFileWriter::errorMessage() const {
    return errorCode_ == 0 ? std::string() : describeSystemError(errorCode_);
}

DurableFileWriter::int_type DurableFileWriter::overflow(int_type ch) {
    if (!writeBuffered()) {
        return traits_type::eof();
    }
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
        *pptr() = traits_type::to_char_type(ch);
        pbump(1);
    }
    return traits_type::not_eof(ch);
}

std::streamsize DurableFileWriter::xsputn(const char* data, std::streamsize count) {
    if (count <= 0) {
        return 0;
    }
    const auto size = static_cast<std::size_t>(count);
    const auto available = static_cast<std::size_t>(epptr() - pptr());
    if (size <= available) {
        std::copy(data, data + size, pptr());
        // A single pbump() takes an int; size <= available <= kBufferSize.
        pbump(static_cast<int>(size));
        return count;
    }
    // Larger than what is left: drain the buffer, then write directly
    // rather than copying a large block through it.
    if (!writeBuffered() || !writeAll(data, size)) {
        return 0;
    }
    return count;
}

int DurableFileWriter::sync() {
    return writeBuffered() ? 0 : -1;
}

bool DurableFileWriter::writeBuffered() noexcept {
    const auto pending = static_cast<std::size_t>(pptr() - pbase());
    const bool ok = writeAll(pbase(), pending);
    setp(buffer_.data(), buffer_.data() + buffer_.size());
    return ok;
}

bool DurableFileWriter::writeAll(const char* data, std::size_t size) noexcept {
    if (errorCode_ != 0) {
        return false;  // never write past a failure: the file is already invalid
    }
#ifdef _WIN32
    if (handle_ == nullptr) {
        errorCode_ = static_cast<int>(ERROR_INVALID_HANDLE);
        return false;
    }
    while (size > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size, std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (::WriteFile(static_cast<HANDLE>(handle_), data, chunk, &written, nullptr) == 0) {
            errorCode_ = lastError();
            return false;
        }
        data += written;
        size -= written;
    }
#else
    if (fd_ < 0) {
        errorCode_ = EBADF;
        return false;
    }
    while (size > 0) {
        const ::ssize_t written = ::write(fd_, data, size);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            errorCode_ = errno;
            return false;
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
#endif
    return true;
}

void DurableFileWriter::commit() {
    const bool written = writeBuffered();
    if (!written) {
        abandon();
        throw PersistenceException("failed writing snapshot to temporary file: " + path_.u8string() + ": "
                                   + errorMessage());
    }
#ifdef _WIN32
    if (::FlushFileBuffers(static_cast<HANDLE>(handle_)) == 0) {
        errorCode_ = lastError();
    }
    if (::CloseHandle(static_cast<HANDLE>(handle_)) == 0 && errorCode_ == 0) {
        errorCode_ = lastError();
    }
    handle_ = nullptr;
#else
    if (const int syncError = fullSync(fd_); syncError != 0) {
        errorCode_ = syncError;
    }
    // close() can report a deferred write error (e.g. on NFS). It is not
    // retried on EINTR: the descriptor is released either way on Linux
    // and macOS, and retrying could close an unrelated, reused descriptor.
    if (::close(fd_) != 0 && errorCode_ == 0) {
        errorCode_ = errno;
    }
    fd_ = -1;
#endif
    if (errorCode_ != 0) {
        throw PersistenceException("failed to flush snapshot to stable storage: " + path_.u8string() + ": "
                                   + errorMessage());
    }
}

void DurableFileWriter::abandon() noexcept {
#ifdef _WIN32
    if (handle_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

#ifndef _WIN32
namespace {

struct DirectorySyncResult {
    bool opened = false;
    int error = 0;  // 0, or the errno of the failed open or sync
};

// Syncs a directory, making changes to its entries (a rename, a created
// or removed file) durable. A file system that cannot sync directories
// counts as success.
DirectorySyncResult syncDirectoryEntries(const std::filesystem::path& directory) noexcept {
    int dirFd = -1;
    do {
        dirFd = ::open(directory.c_str(), O_RDONLY | O_CLOEXEC);
    } while (dirFd < 0 && errno == EINTR);
    if (dirFd < 0) {
        return DirectorySyncResult{false, lastError()};
    }
    const int syncError = fullSync(dirFd);
    ::close(dirFd);
    return DirectorySyncResult{true, syncError != 0 && !isSyncUnsupported(syncError) ? syncError : 0};
}

} // namespace
#endif

void replaceFileDurably(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    // WRITE_THROUGH: MoveFileExW returns only once the rename has been
    // flushed to disk. Windows has no directory handle to sync instead.
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        throw PersistenceException("failed to finalize snapshot at " + to.u8string() + ": "
                                   + describeSystemError(lastError()));
    }
#else
    if (::rename(from.c_str(), to.c_str()) != 0) {
        throw PersistenceException("failed to finalize snapshot at " + to.u8string() + ": "
                                   + describeSystemError(lastError()));
    }

    // The rename is a change to the parent directory, which is only
    // durable once the directory itself is synced.
    std::filesystem::path directory = to.parent_path();
    if (directory.empty()) {
        directory = ".";
    }
    const DirectorySyncResult result = syncDirectoryEntries(directory);
    if (result.error != 0) {
        throw PersistenceException("snapshot written to " + to.u8string() + ", but its directory could not be "
                                   + (result.opened ? "synced" : "opened") + " to make the write durable: "
                                   + describeSystemError(result.error));
    }
#endif
}

void syncDirectory(const std::filesystem::path& directory) {
#ifndef _WIN32
    const DirectorySyncResult result = syncDirectoryEntries(directory);
    if (result.error != 0) {
        throw PersistenceException("could not " + std::string(result.opened ? "sync" : "open")
                                   + " directory " + directory.u8string() + " to make a change to it durable: "
                                   + describeSystemError(result.error));
    }
#else
    static_cast<void>(directory);
#endif
}

} // namespace ledgercore::persistence::detail

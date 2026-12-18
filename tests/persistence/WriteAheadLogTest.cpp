// Tests for the write-ahead log file (src/persistence/src/WriteAheadLog.h):
// durable appends, recovery on open, torn-tail removal, exclusivity, and
// behavior after a real I/O failure and after the writer is killed.
//
// What these cannot show is survival of a power loss: that depends on the
// sync calls made (checked for saves by the strace CI step) and on the
// decoder accepting every torn state a power loss can leave (exhaustively
// tested in WalFormatTest).

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <system_error>

#include "ledgercore/persistence/PersistenceExceptions.h"
#include "TestPlatform.h"

#include "WalFormat.h"
#include "WriteAheadLog.h"

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using ledgercore::persistence::PersistenceException;
using ledgercore::persistence::WalCorruptionException;
using ledgercore::persistence::detail::createWal;
using ledgercore::persistence::detail::encodeWalRecord;
using ledgercore::persistence::detail::kMaxWalPayloadSize;
using ledgercore::persistence::detail::kWalFileHeaderSize;
using ledgercore::persistence::detail::openWal;
using ledgercore::persistence::detail::RecoveredWal;
using ledgercore::persistence::detail::SyncFailureForTesting;
using ledgercore::persistence::detail::WalRecord;

std::string readRawFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void appendRawBytes(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out << bytes;
}

// Payloads of varying size, derived from the sequence number so a
// recovered record can be checked without knowing what was written.
std::string payloadFor(std::uint64_t sequence) {
    return "record " + std::to_string(sequence) + " " + std::string(sequence % 300, 'p');
}

class WriteAheadLogTest : public ::testing::Test {
protected:
    void SetUp() override {
        directory_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_wal");
        path_ = directory_ / "session.wal";
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    std::filesystem::path directory_;
    std::filesystem::path path_;
};

TEST_F(WriteAheadLogTest, ANewLogIsEmptyAndStartsAtItsFirstSequence) {
    createWal(path_, 7);
    const RecoveredWal recovered = openWal(path_);
    EXPECT_EQ(recovered.firstSequence, 7u);
    EXPECT_TRUE(recovered.records.empty());
    EXPECT_EQ(recovered.discardedTailBytes, 0u);
    EXPECT_EQ(recovered.log->nextSequence(), 7u);
    EXPECT_EQ(std::filesystem::file_size(path_), kWalFileHeaderSize);
    EXPECT_FALSE(std::filesystem::exists(directory_ / "session.wal.tmp"));
}

TEST_F(WriteAheadLogTest, CreateNeverReplacesAnExistingFile) {
    {
        std::ofstream existing(path_, std::ios::binary);
        existing << "precious";
    }
    EXPECT_THROW(createWal(path_, 1), PersistenceException);
    EXPECT_EQ(readRawFile(path_), "precious");
}

TEST_F(WriteAheadLogTest, CreateRejectsSequenceZero) {
    EXPECT_THROW(createWal(path_, 0), PersistenceException);
    EXPECT_FALSE(std::filesystem::exists(path_));
}

TEST_F(WriteAheadLogTest, AppendedRecordsSurviveReopening) {
    createWal(path_, 1);
    {
        RecoveredWal opened = openWal(path_);
        for (std::uint64_t expected = 1; expected <= 5; ++expected) {
            EXPECT_EQ(opened.log->append(payloadFor(expected)), expected);
        }
        EXPECT_EQ(opened.log->nextSequence(), 6u);
    }

    const RecoveredWal reopened = openWal(path_);
    ASSERT_EQ(reopened.records.size(), 5u);
    for (std::uint64_t i = 0; i < 5; ++i) {
        EXPECT_EQ(reopened.records[i], (WalRecord{i + 1, payloadFor(i + 1)}));
    }
    EXPECT_EQ(reopened.log->nextSequence(), 6u);
}

TEST_F(WriteAheadLogTest, AppendsContinueAcrossReopens) {
    createWal(path_, 1);
    for (std::uint64_t sequence = 1; sequence <= 4; ++sequence) {
        RecoveredWal opened = openWal(path_);
        EXPECT_EQ(opened.records.size(), sequence - 1);
        EXPECT_EQ(opened.log->append(payloadFor(sequence)), sequence);
    }
    EXPECT_EQ(openWal(path_).records.size(), 4u);
}

TEST_F(WriteAheadLogTest, OpeningAMissingLogFails) {
    EXPECT_THROW(openWal(path_), PersistenceException);
}

TEST_F(WriteAheadLogTest, ATornTailIsRemovedDurablyBeforeTheNextAppend) {
    createWal(path_, 1);
    {
        RecoveredWal opened = openWal(path_);
        opened.log->append("first");
        opened.log->append("second");
    }
    const std::uintmax_t validSize = std::filesystem::file_size(path_);
    // An interrupted third append: only the first 7 bytes reached the disk.
    appendRawBytes(path_, encodeWalRecord(3, "third, never acknowledged").substr(0, 7));

    {
        RecoveredWal opened = openWal(path_);
        EXPECT_EQ(opened.records.size(), 2u);
        EXPECT_EQ(opened.discardedTailBytes, 7u);
        EXPECT_EQ(std::filesystem::file_size(path_), validSize);  // removed before anything else
        EXPECT_EQ(opened.log->append("third, for real"), 3u);
    }

    const RecoveredWal reopened = openWal(path_);
    ASSERT_EQ(reopened.records.size(), 3u);
    EXPECT_EQ(reopened.records[2].payload, "third, for real");
    EXPECT_EQ(reopened.discardedTailBytes, 0u);
}

TEST_F(WriteAheadLogTest, CorruptionIsReportedAndTheFileIsLeftExactlyAsItWas) {
    createWal(path_, 1);
    {
        RecoveredWal opened = openWal(path_);
        opened.log->append("first");
        opened.log->append("second");
        opened.log->append("third");
    }
    std::string bytes = readRawFile(path_);
    bytes[kWalFileHeaderSize + 22] = static_cast<char>(bytes[kWalFileHeaderSize + 22] ^ 0x01);  // inside "first"
    {
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out << bytes;
    }

    EXPECT_THROW(openWal(path_), WalCorruptionException);
    EXPECT_EQ(readRawFile(path_), bytes);
}

TEST_F(WriteAheadLogTest, ALogIsHeldExclusivelyWhileOpen) {
    createWal(path_, 1);
    {
        const RecoveredWal first = openWal(path_);
        EXPECT_THROW(openWal(path_), PersistenceException);
    }
    EXPECT_NO_THROW(openWal(path_));  // released when the first was destroyed
}

TEST_F(WriteAheadLogTest, AnOversizedPayloadIsRejectedAndTheLogStaysUsable) {
    createWal(path_, 1);
    RecoveredWal opened = openWal(path_);
    EXPECT_THROW(opened.log->append(std::string(kMaxWalPayloadSize + 1, 'x')), PersistenceException);
    EXPECT_FALSE(opened.log->isBroken());
    EXPECT_EQ(opened.log->append("fine"), 1u);
}

// A failed sync is never retried (see WriteAheadLog): the log breaks, every
// later append and sync is refused without touching the file, and only
// reopening -- which reads what is really on disk -- makes it usable. The
// record whose sync failed has an unknown outcome: here its bytes are
// still in the OS cache, so reopening recovers it.
TEST_F(WriteAheadLogTest, AFailedSyncIsNeverRetriedAndBreaksTheLogUntilItIsReopened) {
    createWal(path_, 1);
    {
        RecoveredWal opened = openWal(path_);
        opened.log->append("first");
        const std::uint64_t syncsBefore = SyncFailureForTesting::syncCalls();
        {
            const SyncFailureForTesting failure(1, ledgercore::testsupport::kIoErrorCode);
            EXPECT_THROW(opened.log->append("second"), PersistenceException);
        }
        EXPECT_TRUE(opened.log->isBroken());
        EXPECT_THROW(opened.log->append("third"), PersistenceException);
        EXPECT_THROW(opened.log->sync(), PersistenceException);
        EXPECT_EQ(SyncFailureForTesting::syncCalls(), syncsBefore + 1);  // the failed one, never again
    }

    RecoveredWal reopened = openWal(path_);
    ASSERT_EQ(reopened.records.size(), 2u);
    EXPECT_EQ(reopened.records[0].payload, "first");
    EXPECT_EQ(reopened.records[1].payload, "second");
    EXPECT_EQ(reopened.log->append("third"), 3u);
}

#ifndef _WIN32

// Restores a resource limit and a signal disposition on scope exit.
class ScopedFileSizeLimit {
public:
    explicit ScopedFileSizeLimit(rlim_t limit) {
        ::getrlimit(RLIMIT_FSIZE, &original_);
        previousHandler_ = std::signal(SIGXFSZ, SIG_IGN);  // fail the write with EFBIG instead
        rlimit lowered = original_;
        lowered.rlim_cur = limit;
        ::setrlimit(RLIMIT_FSIZE, &lowered);
    }
    ~ScopedFileSizeLimit() {
        ::setrlimit(RLIMIT_FSIZE, &original_);
        std::signal(SIGXFSZ, previousHandler_);
    }
    ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
    ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;

private:
    rlimit original_{};
    void (*previousHandler_)(int) = nullptr;
};

TEST_F(WriteAheadLogTest, AFailedWriteBreaksTheLogUntilItIsReopened) {
    // A real kernel write failure (EFBIG from the process file-size limit),
    // hit partway through a record.
    createWal(path_, 1);
    {
        RecoveredWal opened = openWal(path_);
        opened.log->append("first");
        opened.log->append("second");
        const auto sizeBefore = static_cast<rlim_t>(std::filesystem::file_size(path_));
        {
            const ScopedFileSizeLimit limit(sizeBefore + 10);
            EXPECT_THROW(opened.log->append(std::string(100, 'x')), PersistenceException);
        }
        EXPECT_TRUE(opened.log->isBroken());
        // The limit is gone, but the log does not retry: it must be reopened.
        EXPECT_THROW(opened.log->append("after the failure"), PersistenceException);
    }

    {
        RecoveredWal reopened = openWal(path_);
        ASSERT_EQ(reopened.records.size(), 2u);
        EXPECT_EQ(reopened.records[1].payload, "second");
        EXPECT_LE(reopened.discardedTailBytes, 10u);  // whatever part of the record got written
        EXPECT_EQ(reopened.log->append("third"), 3u);
    }
    EXPECT_EQ(openWal(path_).records.size(), 3u);
}

// Reads exactly one acknowledged sequence number from the pipe; false on EOF.
bool readAcknowledgement(int fd, std::uint64_t& sequence) {
    char buffer[sizeof(sequence)];
    std::size_t done = 0;
    while (done < sizeof(buffer)) {
        const ::ssize_t got = ::read(fd, buffer + done, sizeof(buffer) - done);
        if (got <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(got);
    }
    std::memcpy(&sequence, buffer, sizeof(sequence));
    return true;
}

TEST_F(WriteAheadLogTest, AcknowledgedRecordsSurviveTheWriterBeingKilled) {
    // A child process appends as fast as it can, reporting each sequence
    // number only after append() returned; it is killed with SIGKILL at a
    // random point. Every acknowledged record must be recovered, in order
    // and intact, and the next writer must be able to continue -- repeated
    // across many kills.
    createWal(path_, 1);
    std::mt19937 random(20261215);
    std::uint64_t highestAcknowledged = 0;

    for (int cycle = 0; cycle < 12; ++cycle) {
        int pipeFds[2];
        ASSERT_EQ(::pipe(pipeFds), 0);
        const pid_t child = ::fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            ::close(pipeFds[0]);
            try {
                RecoveredWal opened = openWal(path_);
                while (true) {
                    const std::uint64_t sequence = opened.log->append(payloadFor(opened.log->nextSequence()));
                    if (::write(pipeFds[1], &sequence, sizeof(sequence)) != static_cast<::ssize_t>(sizeof(sequence))) {
                        ::_exit(3);
                    }
                }
            } catch (...) {
                ::_exit(2);
            }
        }

        ::close(pipeFds[1]);
        const int wanted = 1 + static_cast<int>(random() % 15);
        bool childAlive = true;
        for (int i = 0; i < wanted && childAlive; ++i) {
            std::uint64_t sequence = 0;
            childAlive = readAcknowledgement(pipeFds[0], sequence);
            if (childAlive) {
                EXPECT_GT(sequence, highestAcknowledged);
                highestAcknowledged = sequence;
                if (i == 0) {
                    // The running child holds the log: a second writer is refused.
                    EXPECT_THROW(openWal(path_), PersistenceException);
                }
            }
        }
        ::kill(child, SIGKILL);
        int status = 0;
        ::waitpid(child, &status, 0);
        ::close(pipeFds[0]);
        ASSERT_TRUE(childAlive) << "the writer exited on its own in cycle " << cycle << ", status " << status;
        ASSERT_TRUE(WIFSIGNALED(status)) << "cycle " << cycle;

        const RecoveredWal recovered = openWal(path_);
        ASSERT_GE(recovered.records.size(), highestAcknowledged) << "an acknowledged record was lost in cycle " << cycle;
        for (std::size_t i = 0; i < recovered.records.size(); ++i) {
            ASSERT_EQ(recovered.records[i].sequence, i + 1) << "cycle " << cycle;
            ASSERT_EQ(recovered.records[i].payload, payloadFor(i + 1)) << "cycle " << cycle;
        }
        // Recovered-but-unacknowledged records (an append that finished
        // just before the kill) are legitimate; count them as written.
        highestAcknowledged = recovered.records.size();
    }
}

#endif

} // namespace

// Tests for the crash-safe file primitive under persistence::save()
// (src/persistence/src/DurableFile.h). What these can check is the
// observable contract: exact bytes, error reporting, and what is left on
// disk after each failure. That the data is actually flushed before the
// rename (fsync / F_FULLFSYNC, then a directory sync) is a property of the
// system calls made, not of the resulting files; CI checks that order
// separately by running the CLI under strace.

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <sstream>
#include <string>
#include <system_error>

#include "ledgercore/persistence/PersistenceExceptions.h"
#include "TestPlatform.h"

#include "DurableFile.h"

namespace {

using ledgercore::persistence::PersistenceException;
using ledgercore::persistence::detail::DurableFileWriter;
using ledgercore::persistence::detail::replaceFileDurably;

std::string readRawFile(const std::filesystem::path& path) {
    // Via rdbuf(), as SessionStoreTest does: constructing a std::string from
    // istreambuf_iterators trips a GCC 13 -Wnull-dereference false positive.
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void writeRawFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

// A fresh directory per test, removed afterwards.
class DurableFileTest : public ::testing::Test {
protected:
    void SetUp() override { directory_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_durable"); }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    std::filesystem::path path(const std::string& name) const { return directory_ / name; }

    std::filesystem::path directory_;
};

// Writes content through a DurableFileWriter and commits it.
void writeDurably(const std::filesystem::path& path, const std::string& content) {
    DurableFileWriter file(path);
    std::ostream out(&file);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    ASSERT_TRUE(out);
    file.commit();
}

TEST_F(DurableFileTest, CommittedFileHoldsExactlyTheBytesWritten) {
    // No text-mode translation: CR, LF, and NUL bytes all survive unchanged.
    const std::string content = std::string("header\r\nline two\n") + '\0' + "after-nul\n";
    writeDurably(path("small.snapshot"), content);
    EXPECT_EQ(readRawFile(path("small.snapshot")), content);
}

TEST_F(DurableFileTest, WritesLargerThanTheBufferArriveIntactAndInOrder) {
    // A small prefix leaves the 64 KiB buffer partly full, so the large
    // block then takes the drain-and-write-directly path.
    std::string block(std::size_t{200} * 1024, '\0');
    for (std::size_t i = 0; i < block.size(); ++i) {
        block[i] = static_cast<char>('a' + static_cast<char>(i % 26));
    }
    const std::string content = "prefix:" + block + ":suffix";
    writeDurably(path("large.snapshot"), content);
    EXPECT_EQ(readRawFile(path("large.snapshot")), content);
}

TEST_F(DurableFileTest, ManySingleCharacterWritesCrossBufferBoundaries) {
    std::string expected;
    {
        DurableFileWriter file(path("chars.snapshot"));
        std::ostream out(&file);
        for (std::size_t i = 0; i < std::size_t{150} * 1024; ++i) {
            const char c = static_cast<char>('0' + static_cast<char>(i % 10));
            out.put(c);
            expected.push_back(c);
        }
        out.flush();
        ASSERT_TRUE(out);
        file.commit();
    }
    EXPECT_EQ(readRawFile(path("chars.snapshot")), expected);
}

TEST_F(DurableFileTest, EmptyFileCommitsAsAnEmptyFile) {
    writeDurably(path("empty.snapshot"), "");
    ASSERT_TRUE(std::filesystem::exists(path("empty.snapshot")));
    EXPECT_EQ(std::filesystem::file_size(path("empty.snapshot")), 0U);
}

TEST_F(DurableFileTest, OpeningTruncatesAnExistingFile) {
    writeRawFile(path("existing.snapshot"), "old content that is much longer than the new content");
    writeDurably(path("existing.snapshot"), "new");
    EXPECT_EQ(readRawFile(path("existing.snapshot")), "new");
}

TEST_F(DurableFileTest, OpeningADirectoryThrowsAndLeavesTheDirectoryAlone) {
    ASSERT_TRUE(std::filesystem::create_directory(path("occupied.tmp")));
    writeRawFile(path("occupied.tmp") / "inner.txt", "keep me");

    EXPECT_THROW(DurableFileWriter file(path("occupied.tmp")), PersistenceException);

    EXPECT_TRUE(std::filesystem::is_directory(path("occupied.tmp")));
    EXPECT_EQ(readRawFile(path("occupied.tmp") / "inner.txt"), "keep me");
}

TEST_F(DurableFileTest, OpeningInAMissingDirectoryThrows) {
    EXPECT_THROW(DurableFileWriter file(path("missing") / "x.tmp"), PersistenceException);
    EXPECT_FALSE(std::filesystem::exists(path("missing")));
}

TEST_F(DurableFileTest, AbandonReleasesTheFileSoItCanBeRemoved) {
    // On Windows the writer holds the file open without sharing, so this
    // removal fails unless abandon() really closed the handle.
    DurableFileWriter file(path("abandoned.tmp"));
    std::ostream out(&file);
    out << "partial";
    file.abandon();
    file.abandon();  // idempotent

    std::error_code ec;
    EXPECT_TRUE(std::filesystem::remove(path("abandoned.tmp"), ec));
    EXPECT_FALSE(ec);
}

TEST_F(DurableFileTest, CommitAfterCommitThrowsBecauseTheFileIsClosed) {
    DurableFileWriter file(path("twice.snapshot"));
    file.commit();
    EXPECT_THROW(file.commit(), PersistenceException);
}

TEST_F(DurableFileTest, ErrorMessageIsEmptyWhenNothingFailed) {
    DurableFileWriter file(path("ok.snapshot"));
    std::ostream out(&file);
    out << "fine";
    out.flush();
    EXPECT_EQ(file.errorMessage(), "");
    file.commit();
}

#ifndef _WIN32
TEST_F(DurableFileTest, WriteFailureIsReportedNotLost) {
    // /dev/full accepts open() but fails every write with ENOSPC: a real
    // "disk full" without filling a disk. It exists on Linux, not macOS.
    const std::filesystem::path deviceFull("/dev/full");
    if (!std::filesystem::exists(deviceFull)) {
        GTEST_SKIP() << "/dev/full is not available on this platform";
    }

    DurableFileWriter file(deviceFull);
    std::ostream out(&file);
    out << "this write cannot succeed";
    out.flush();

    EXPECT_FALSE(out);
    EXPECT_NE(file.errorMessage(), "");
    EXPECT_THROW(file.commit(), PersistenceException);
}
#endif

TEST_F(DurableFileTest, ReplaceMovesTheFileOverAnExistingTarget) {
    writeRawFile(path("target.snapshot"), "previous");
    writeDurably(path("target.snapshot.tmp"), "replacement");

    replaceFileDurably(path("target.snapshot.tmp"), path("target.snapshot"));

    EXPECT_EQ(readRawFile(path("target.snapshot")), "replacement");
    EXPECT_FALSE(std::filesystem::exists(path("target.snapshot.tmp")));
}

TEST_F(DurableFileTest, ReplaceCreatesTheTargetWhenItDoesNotExist) {
    writeDurably(path("fresh.snapshot.tmp"), "first save");
    replaceFileDurably(path("fresh.snapshot.tmp"), path("fresh.snapshot"));
    EXPECT_EQ(readRawFile(path("fresh.snapshot")), "first save");
}

TEST_F(DurableFileTest, ReplaceWithAMissingSourceThrowsAndLeavesTheTargetUntouched) {
    writeRawFile(path("target.snapshot"), "previous");
    EXPECT_THROW(replaceFileDurably(path("absent.tmp"), path("target.snapshot")), PersistenceException);
    EXPECT_EQ(readRawFile(path("target.snapshot")), "previous");
}

TEST_F(DurableFileTest, ReplaceWorksWithBareFileNamesInTheCurrentDirectory) {
    // A path with no parent component must sync "." rather than "".
    const std::filesystem::path original = std::filesystem::current_path();
    std::filesystem::current_path(directory_);
    writeDurably("bare.snapshot.tmp", "bare");
    EXPECT_NO_THROW(replaceFileDurably("bare.snapshot.tmp", "bare.snapshot"));
    std::filesystem::current_path(original);

    EXPECT_EQ(readRawFile(path("bare.snapshot")), "bare");
}

} // namespace

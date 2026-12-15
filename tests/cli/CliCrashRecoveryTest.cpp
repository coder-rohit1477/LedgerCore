// The data directory's promise, tested on the real ledgercore binary: a
// change the CLI reported as made survives the process being killed at
// any moment -- including during a checkpoint.
//
// The test drives `ledgercore --data-dir <dir>` as a REPL over pipes. A
// change counts as acknowledged once its success line ("posted entry #")
// has been read back. Each cycle sends a run of acknowledged changes and
// checkpoints, then one more command -- a post or a checkpoint -- and
// SIGKILLs the process after a random delay, while that command may be
// anywhere between not started and finished. The next cycle restarts the
// CLI on the same directory (which must open and recover) and carries on.
//
// At the end, the journal must contain every acknowledged entry exactly
// once, and nothing that was never sent; an entry whose post was in
// flight at a kill may or may not be there (its outcome is unknown, as
// with any database).
//
// POSIX only: it needs fork/exec, pipes, and SIGKILL. What SIGKILL cannot
// show is survival of a power loss; that rests on the sync calls (the
// strace CI steps) and the log format's torn-write handling (WalFormatTest).

#ifndef _WIN32

#include <gtest/gtest.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <random>
#include <regex>
#include <set>
#include <string>
#include <system_error>

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "TestPlatform.h"

#ifndef LEDGERCORE_CLI_PATH
#error "LEDGERCORE_CLI_PATH must be defined by CMake"
#endif

namespace {

// Ignores SIGPIPE for its lifetime: writing a command to a process that
// has just been killed must fail the write, not kill the test.
class ScopedIgnoreSigpipe {
public:
    ScopedIgnoreSigpipe() : previous_(std::signal(SIGPIPE, SIG_IGN)) {}
    ~ScopedIgnoreSigpipe() { std::signal(SIGPIPE, previous_); }
    ScopedIgnoreSigpipe(const ScopedIgnoreSigpipe&) = delete;
    ScopedIgnoreSigpipe& operator=(const ScopedIgnoreSigpipe&) = delete;

private:
    void (*previous_)(int);
};

// `ledgercore --data-dir <directory>` with its stdin and its combined
// stdout and stderr connected to pipes.
class CliProcess {
public:
    explicit CliProcess(const std::string& directory) {
        int input[2];
        int output[2];
        if (::pipe(input) != 0 || ::pipe(output) != 0) {
            throw std::system_error(errno, std::generic_category(), "pipe");
        }
        pid_ = ::fork();
        if (pid_ < 0) {
            throw std::system_error(errno, std::generic_category(), "fork");
        }
        if (pid_ == 0) {
            ::dup2(input[0], STDIN_FILENO);
            ::dup2(output[1], STDOUT_FILENO);
            ::dup2(output[1], STDERR_FILENO);
            ::close(input[0]);
            ::close(input[1]);
            ::close(output[0]);
            ::close(output[1]);
            ::execl(LEDGERCORE_CLI_PATH, "ledgercore", "--data-dir", directory.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(input[0]);
        ::close(output[1]);
        in_ = input[1];
        out_ = output[0];
    }

    ~CliProcess() {
        kill();
        ::close(in_);
        ::close(out_);
    }

    CliProcess(const CliProcess&) = delete;
    CliProcess& operator=(const CliProcess&) = delete;

    // False if the process can no longer read (it exited or was killed).
    bool send(const std::string& line) {
        const std::string data = line + "\n";
        std::size_t done = 0;
        while (done < data.size()) {
            const ::ssize_t wrote = ::write(in_, data.data() + done, data.size() - done);
            if (wrote < 0 && errno == EINTR) {
                continue;
            }
            if (wrote <= 0) {
                return false;
            }
            done += static_cast<std::size_t>(wrote);
        }
        return true;
    }

    // Reads output until text appears after everything already matched;
    // false if an error is reported first, on end of output, or after
    // timeoutMs without it.
    bool waitFor(const std::string& text, int timeoutMs = 20000) {
        while (true) {
            const std::size_t found = output_.find(text, matched_);
            const std::size_t error = output_.find("error: ", matched_);
            if (found != std::string::npos && (error == std::string::npos || found < error)) {
                matched_ = found + text.size();
                return true;
            }
            if (error != std::string::npos) {
                return false;
            }
            pollfd ready{out_, POLLIN, 0};
            const int polled = ::poll(&ready, 1, timeoutMs);
            if (polled < 0 && errno == EINTR) {
                continue;
            }
            if (polled <= 0) {
                return false;
            }
            char buffer[4096];
            const ::ssize_t got = ::read(out_, buffer, sizeof(buffer));
            if (got <= 0) {
                return false;
            }
            output_.append(buffer, static_cast<std::size_t>(got));
        }
    }

    // Everything read so far.
    const std::string& output() const { return output_; }

    void kill() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            ::waitpid(pid_, &status, 0);
            pid_ = -1;
        }
    }

private:
    pid_t pid_ = -1;
    int in_ = -1;
    int out_ = -1;
    std::string output_;
    std::size_t matched_ = 0;
};

std::string postFor(int entry) {
    return "post --date 2026-03-01 --description entry-" + std::to_string(entry)
           + " --debit 1000:1.00 --credit 4000:1.00";
}

class CliCrashRecoveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_cli_crash");
        directory_ = (root_ / "ledger").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    std::filesystem::path root_;
    std::string directory_;
};

TEST_F(CliCrashRecoveryTest, EveryChangeReportedAsMadeSurvivesTheProcessBeingKilled) {
    const ScopedIgnoreSigpipe ignoreSigpipe;
    std::mt19937 random(20261215);  // fixed: a failure reproduces exactly
    std::set<int> acknowledged;
    std::set<int> inFlightAtAKill;
    int checkpointsInFlightAtAKill = 0;
    int nextEntry = 1;

    {
        CliProcess cli(directory_);
        ASSERT_TRUE(cli.send("account create-root --code 1000 --name Cash --type asset"));
        ASSERT_TRUE(cli.waitFor("created root account 1000")) << cli.output();
        ASSERT_TRUE(cli.send("account create-root --code 4000 --name Sales --type revenue"));
        ASSERT_TRUE(cli.waitFor("created root account 4000")) << cli.output();
    }

    constexpr int kCycles = 25;
    for (int cycle = 0; cycle < kCycles; ++cycle) {
        CliProcess cli(directory_);
        ASSERT_TRUE(cli.waitFor("every change is saved as it is made")) << "cycle " << cycle << ":\n" << cli.output();

        const int acknowledgedThisCycle = std::uniform_int_distribution<int>(2, 20)(random);
        for (int i = 0; i < acknowledgedThisCycle; ++i) {
            if (std::uniform_int_distribution<int>(0, 5)(random) == 0) {
                ASSERT_TRUE(cli.send("checkpoint"));
                ASSERT_TRUE(cli.waitFor("checkpoint: ")) << cli.output();
            }
            ASSERT_TRUE(cli.send(postFor(nextEntry)));
            ASSERT_TRUE(cli.waitFor("posted entry #")) << "cycle " << cycle << ":\n" << cli.output();
            acknowledged.insert(nextEntry++);
        }

        // One more command, killed somewhere between not started and done.
        if (std::uniform_int_distribution<int>(0, 2)(random) == 0) {
            cli.send("checkpoint");
            ++checkpointsInFlightAtAKill;
        } else {
            cli.send(postFor(nextEntry));
            inFlightAtAKill.insert(nextEntry++);
        }
        ::usleep(static_cast<useconds_t>(std::uniform_int_distribution<int>(0, 600)(random)));
        cli.kill();
    }
    ASSERT_GT(checkpointsInFlightAtAKill, 0) << "the seed should also kill some checkpoints";

    CliProcess reader(directory_);
    ASSERT_TRUE(reader.waitFor("every change is saved as it is made")) << reader.output();
    ASSERT_TRUE(reader.send("journal"));
    ASSERT_TRUE(reader.send("exit"));
    reader.waitFor("\x01");  // reads until the CLI exits (never matches)
    const std::string& journal = reader.output();

    std::map<int, int> found;  // entry -> times it appears
    const std::regex description("\"entry-([0-9]+)\"");
    for (auto it = std::sregex_iterator(journal.begin(), journal.end(), description); it != std::sregex_iterator();
         ++it) {
        ++found[std::stoi((*it)[1].str())];
    }

    for (const int entry : acknowledged) {
        EXPECT_EQ(found.count(entry), 1u) << "acknowledged entry-" << entry << " was lost";
    }
    for (const auto& [entry, times] : found) {
        EXPECT_EQ(times, 1) << "entry-" << entry << " appears " << times << " times";
        EXPECT_TRUE(acknowledged.count(entry) == 1 || inFlightAtAKill.count(entry) == 1)
            << "entry-" << entry << " was never sent";
    }
    std::cout << "[          ] " << acknowledged.size() << " acknowledged entries and " << kCycles << " kills ("
              << checkpointsInFlightAtAKill << " during a checkpoint); "
              << found.size() - acknowledged.size() << " of " << inFlightAtAKill.size()
              << " in-flight posts were also recovered\n";
}

} // namespace

#endif // _WIN32

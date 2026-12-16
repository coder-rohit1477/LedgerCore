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
// The second test makes that outcome known, as a client with idempotency
// keys does: every post carries a key, and after each kill the post whose
// reply never came is sent again, with the same key. Each cycle ends one
// of three ways, so that both outcomes are certain to be exercised rather
// than left to timing:
//   - the request is lost on the way: the process is frozen (SIGSTOP)
//     before it can read the post, then killed -- the retry must post it;
//   - the reply is lost: the process is killed after reporting the post
//     -- the retry must find it already made;
//   - unknown: killed after a random delay, like the first test -- the
//     retry may do either.
// The journal must then hold *every* entry sent, exactly once:
// at-least-once delivery plus idempotency is exactly once.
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
#include <optional>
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
        return waitForEither(text, text, timeoutMs) == 0;
    }

    // Like waitFor(), for whichever of first and second appears first:
    // returns 0 or 1, or -1 as waitFor() returns false.
    int waitForEither(const std::string& first, const std::string& second, int timeoutMs = 20000) {
        while (true) {
            const std::size_t foundFirst = output_.find(first, matched_);
            const std::size_t foundSecond = output_.find(second, matched_);
            const int which = foundSecond < foundFirst ? 1 : 0;
            const std::size_t found = which == 1 ? foundSecond : foundFirst;
            const std::size_t error = output_.find("error: ", matched_);
            if (found != std::string::npos && (error == std::string::npos || found < error)) {
                matched_ = found + (which == 1 ? second : first).size();
                return which;
            }
            if (error != std::string::npos) {
                return -1;
            }
            pollfd ready{out_, POLLIN, 0};
            const int polled = ::poll(&ready, 1, timeoutMs);
            if (polled < 0 && errno == EINTR) {
                continue;
            }
            if (polled <= 0) {
                return -1;
            }
            char buffer[4096];
            const ::ssize_t got = ::read(out_, buffer, sizeof(buffer));
            if (got <= 0) {
                return -1;
            }
            output_.append(buffer, static_cast<std::size_t>(got));
        }
    }

    // Everything read so far.
    const std::string& output() const { return output_; }

    // Freezes the process (SIGSTOP), returning once it is stopped: it will
    // read nothing more, so a command sent now never reaches it.
    bool freeze() {
        int status = 0;
        return pid_ > 0 && ::kill(pid_, SIGSTOP) == 0 && ::waitpid(pid_, &status, WUNTRACED) == pid_
               && WIFSTOPPED(status);
    }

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

// The same post, as a client that retries would send it.
std::string keyedPostFor(int entry) {
    return postFor(entry) + " --key entry-" + std::to_string(entry);
}

// entry -> how many times "entry-<N>" appears in the journal.
std::map<int, int> entriesInJournal(const std::string& directory);

std::map<int, int> entriesInJournal(const std::string& directory) {
    CliProcess reader(directory);
    EXPECT_TRUE(reader.waitFor("every change is saved as it is made")) << reader.output();
    EXPECT_TRUE(reader.send("journal"));
    EXPECT_TRUE(reader.send("exit"));
    reader.waitFor("\x01");  // reads until the CLI exits (never matches)
    const std::string& journal = reader.output();

    std::map<int, int> found;
    const std::regex description("\"entry-([0-9]+)\"");
    for (auto it = std::sregex_iterator(journal.begin(), journal.end(), description); it != std::sregex_iterator();
         ++it) {
        ++found[std::stoi((*it)[1].str())];
    }
    return found;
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

    const std::map<int, int> found = entriesInJournal(directory_);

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

TEST_F(CliCrashRecoveryTest, WithIdempotencyKeysEveryPostSentIsMadeExactlyOnce) {
    const ScopedIgnoreSigpipe ignoreSigpipe;
    std::mt19937 random(20261216);  // fixed: a failure reproduces exactly
    enum class Loss { Request, Reply, Unknown };
    int sent = 0;                    // entries 1..sent were all sent
    int retriesReplayed = 0;         // the killed post had been made
    int retriesPosted = 0;           // it had not: the retry made it
    std::optional<int> inFlight;     // a post whose reply a kill cut off
    Loss lost = Loss::Unknown;       // ...and how
    const auto retry = [&](CliProcess& cli) {
        ASSERT_TRUE(cli.send(keyedPostFor(*inFlight)));
        const int answer = cli.waitForEither("posted entry #", "was already posted with key");
        ASSERT_NE(answer, -1) << cli.output();
        if (lost == Loss::Request) {
            EXPECT_EQ(answer, 0) << "entry-" << *inFlight << " was never received, yet already posted";
        } else if (lost == Loss::Reply) {
            EXPECT_EQ(answer, 1) << "entry-" << *inFlight << " was reported posted, yet posted again";
        }
        ++(answer == 0 ? retriesPosted : retriesReplayed);
        inFlight.reset();
    };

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

        // First, the client retries the post whose outcome it never heard.
        if (inFlight.has_value()) {
            retry(cli);
        }

        const int acknowledgedThisCycle = std::uniform_int_distribution<int>(2, 20)(random);
        for (int i = 0; i < acknowledgedThisCycle; ++i) {
            if (std::uniform_int_distribution<int>(0, 5)(random) == 0) {
                ASSERT_TRUE(cli.send("checkpoint"));
                ASSERT_TRUE(cli.waitFor("checkpoint: ")) << cli.output();
            }
            ASSERT_TRUE(cli.send(keyedPostFor(++sent)));
            ASSERT_TRUE(cli.waitFor("posted entry #")) << "cycle " << cycle << ":\n" << cli.output();
        }

        inFlight = ++sent;
        lost = static_cast<Loss>(std::uniform_int_distribution<int>(0, 2)(random));
        if (lost == Loss::Request) {
            ASSERT_TRUE(cli.freeze());
            cli.send(keyedPostFor(sent));
        } else if (lost == Loss::Reply) {
            ASSERT_TRUE(cli.send(keyedPostFor(sent)));
            ASSERT_TRUE(cli.waitFor("posted entry #")) << cli.output();
        } else {
            cli.send(keyedPostFor(sent));
            ::usleep(static_cast<useconds_t>(std::uniform_int_distribution<int>(0, 600)(random)));
        }
        cli.kill();
    }
    {
        CliProcess cli(directory_);
        retry(cli);
    }
    // Both kinds of retry must happen, or the test proved less than it says.
    ASSERT_GT(retriesReplayed, 0) << "no kill landed after a post was logged";
    ASSERT_GT(retriesPosted, 0) << "no kill landed before a post was logged";

    const std::map<int, int> found = entriesInJournal(directory_);
    for (int entry = 1; entry <= sent; ++entry) {
        const auto it = found.find(entry);
        EXPECT_TRUE(it != found.end() && it->second == 1)
            << "entry-" << entry << " appears " << (it == found.end() ? 0 : it->second) << " times";
    }
    EXPECT_EQ(found.size(), static_cast<std::size_t>(sent)) << "the journal holds an entry never sent";
    std::cout << "[          ] " << sent << " entries sent, " << kCycles << " kills: " << retriesReplayed
              << " retries found their post already made, " << retriesPosted << " made it; every entry exactly once\n";
}

} // namespace

#endif // _WIN32

// The real ledgercore-server executable as a supervisor sees it: exit
// codes, a graceful stop, a log failure that takes it out of service, and
// SIGKILL under concurrent load -- with clients that retry, as real ones
// do, every key must end up posted exactly once.
//
// POSIX only: it needs fork/exec, pipes, SIGKILL, and RLIMIT_FSIZE.

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "TestPlatform.h"

namespace {

namespace fs = std::filesystem;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

class ScopedIgnoreSigpipe {
public:
    ScopedIgnoreSigpipe() : previous_(std::signal(SIGPIPE, SIG_IGN)) {}
    ~ScopedIgnoreSigpipe() { std::signal(SIGPIPE, previous_); }
    ScopedIgnoreSigpipe(const ScopedIgnoreSigpipe&) = delete;
    ScopedIgnoreSigpipe& operator=(const ScopedIgnoreSigpipe&) = delete;

private:
    void (*previous_)(int);
};

// ledgercore-server with the given arguments; stdout (where it announces
// its address) on a pipe, stderr (the request log) in a file.
class ServerProcess {
public:
    ServerProcess(const std::vector<std::string>& args, const fs::path& stderrFile,
                  std::optional<rlim_t> fileSizeLimit = std::nullopt) {
        int output[2];
        if (::pipe(output) != 0) {
            throw std::system_error(errno, std::generic_category(), "pipe");
        }
        std::vector<std::string> argv{"ledgercore-server"};
        argv.insert(argv.end(), args.begin(), args.end());
        std::vector<char*> pointers;
        for (std::string& arg : argv) {
            pointers.push_back(arg.data());
        }
        pointers.push_back(nullptr);
        const std::string errorPath = stderrFile.string();

        pid_ = ::fork();
        if (pid_ < 0) {
            throw std::system_error(errno, std::generic_category(), "fork");
        }
        if (pid_ == 0) {
            ::dup2(output[1], STDOUT_FILENO);
            const int error = ::open(errorPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (error >= 0) {
                ::dup2(error, STDERR_FILENO);
            }
            ::close(output[0]);
            ::close(output[1]);
            if (fileSizeLimit) {
                // Writes past the limit fail with EFBIG; an ignored signal
                // stays ignored across exec.
                std::signal(SIGXFSZ, SIG_IGN);
                rlimit limit{};
                ::getrlimit(RLIMIT_FSIZE, &limit);
                limit.rlim_cur = *fileSizeLimit;
                ::setrlimit(RLIMIT_FSIZE, &limit);
            }
            ::execv(LEDGERCORE_SERVER_PATH, pointers.data());
            ::_exit(127);
        }
        ::close(output[1]);
        out_ = output[0];
    }

    ~ServerProcess() {
        kill();
        ::close(out_);
    }

    ServerProcess(const ServerProcess&) = delete;
    ServerProcess& operator=(const ServerProcess&) = delete;

    // Waits for "listening on http://host:port" and returns the port, or
    // -1 if the process ends or says nothing within the timeout.
    int waitUntilListening(int timeoutMs = 30000) {
        const std::string marker = "listening on http://";
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        while (true) {
            const std::size_t at = output_.find(marker);
            const std::size_t end = at == std::string::npos ? std::string::npos : output_.find('\n', at);
            if (end != std::string::npos) {
                const std::string address = output_.substr(at + marker.size(), end - at - marker.size());
                return std::stoi(address.substr(address.rfind(':') + 1));
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) {
                return -1;
            }
            pollfd ready{out_, POLLIN, 0};
            const int polled = ::poll(&ready, 1, static_cast<int>(left));
            if (polled < 0 && errno == EINTR) {
                continue;
            }
            if (polled <= 0) {
                return -1;
            }
            char buffer[512];
            const ::ssize_t got = ::read(out_, buffer, sizeof(buffer));
            if (got <= 0) {
                return -1;
            }
            output_.append(buffer, static_cast<std::size_t>(got));
        }
    }

    // Waits for the process to exit by itself: its exit code, or -1 if it
    // was killed by a signal or is still running after the timeout.
    int waitForExit(int timeoutMs = 30000) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        while (pid_ > 0) {
            int status = 0;
            const pid_t done = ::waitpid(pid_, &status, WNOHANG);
            if (done == pid_) {
                pid_ = -1;
                return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            }
            if (Clock::now() > deadline) {
                return -1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return -1;
    }

    int terminate() {
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
        }
        return waitForExit();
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
    int out_ = -1;
    std::string output_;
};

std::string entryBody(const std::string& amount) {
    return json{{"date", "2026-03-01"},
                {"description", "Sale"},
                {"lines", json::array({json{{"account", "1000"}, {"debit", amount}},
                                       json{{"account", "4000"}, {"credit", amount}}})}}
        .dump();
}

httplib::Client clientFor(int port) {
    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(2);
    client.set_read_timeout(10);
    return client;
}

void addStandardAccounts(int port) {
    httplib::Client client = clientFor(port);
    for (const auto& [code, type] : std::vector<std::pair<std::string, std::string>>{{"1000", "asset"},
                                                                                     {"4000", "revenue"}}) {
        const auto result = client.Post("/v1/accounts", json{{"code", code}, {"name", code}, {"type", type}}.dump(),
                                        "application/json");
        ASSERT_TRUE(result);
        ASSERT_EQ(result->status, 201) << result->body;
    }
}

// Every entry, a page at a time.
std::vector<json> allEntries(int port) {
    httplib::Client client = clientFor(port);
    std::vector<json> entries;
    std::string path = "/v1/entries?limit=1000";
    while (true) {
        const auto result = client.Get(path);
        if (!result || result->status != 200) {
            throw std::runtime_error("listing entries failed");
        }
        const json page = json::parse(result->body);
        for (const json& entry : page.at("entries")) {
            entries.push_back(entry);
        }
        if (page.at("next_after").is_null()) {
            return entries;
        }
        path = "/v1/entries?limit=1000&after=" + std::to_string(page.at("next_after").get<long long>());
    }
}

class ServerProcessTest : public ::testing::Test {
protected:
    void SetUp() override { root_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_server_process"); }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    std::vector<std::string> args(int port = 0) const {
        return {"--data-dir", (root_ / "ledger").string(), "--port", std::to_string(port), "--threads", "4"};
    }

    fs::path log() const { return root_ / "server.log"; }

    fs::path root_;
    ScopedIgnoreSigpipe ignoreSigpipe_;
};

TEST_F(ServerProcessTest, UsageErrorsExit2AndAnUnusableDataDirectoryExits1) {
    for (const auto& bad : std::vector<std::vector<std::string>>{{},
                                                                 {"--port", "8080"},
                                                                 {"--data-dir"},
                                                                 {"--data-dir", "x", "--port", "65536"},
                                                                 {"--data-dir", "x", "--port", "http"},
                                                                 {"--data-dir", "x", "--threads", "0"},
                                                                 {"--data-dir", "x", "--verbose", "1"}}) {
        ServerProcess server(bad, log());
        EXPECT_EQ(server.waitForExit(), 2) << (bad.empty() ? "(no arguments)" : bad.front());
    }
    ServerProcess help({"--help"}, log());
    EXPECT_EQ(help.waitForExit(), 0);

    // A file where the data directory should be.
    { std::ofstream(root_ / "ledger") << "not a directory"; }
    ServerProcess unusable(args(), log());
    EXPECT_EQ(unusable.waitForExit(), 1);
}

TEST_F(ServerProcessTest, SigtermStopsItGracefullyAndAnotherInstanceCannotShareTheDirectory) {
    ServerProcess server(args(), log());
    const int port = server.waitUntilListening();
    ASSERT_GT(port, 0);
    addStandardAccounts(port);

    // The data directory is locked: a second server on it fails to start.
    ServerProcess second(args(), log());
    EXPECT_EQ(second.waitForExit(), 1);

    httplib::Client client = clientFor(port);
    const auto posted = client.Post("/v1/entries", {{"Idempotency-Key", "k"}}, entryBody("1.00"), "application/json");
    ASSERT_TRUE(posted);
    EXPECT_EQ(posted->status, 201);
    EXPECT_EQ(server.terminate(), 0);
    EXPECT_TRUE(fs::exists(root_ / "ledger" / "snapshot-00000000000000000003"));  // checkpointed on the way out

    ServerProcess restarted(args(), log());
    const int newPort = restarted.waitUntilListening();
    ASSERT_GT(newPort, 0);
    EXPECT_EQ(allEntries(newPort).size(), 1u);
    EXPECT_EQ(restarted.terminate(), 0);
}

// A log write fails (EFBIG, from a file size limit): the server answers
// 503, stops itself with exit code 1, and a restart without the limit
// holds exactly the postings that were acknowledged.
TEST_F(ServerProcessTest, ALogFailureStopsItAndARestartRecoversTheAcknowledgedPostings) {
    std::set<std::string> acknowledged;
    {
        ServerProcess server(args(), log(), rlim_t{4096});
        const int port = server.waitUntilListening();
        ASSERT_GT(port, 0);
        addStandardAccounts(port);
        httplib::Client client = clientFor(port);
        bool sawUnavailable = false;
        for (int i = 0; i < 1000 && !sawUnavailable; ++i) {
            const std::string key = "k" + std::to_string(i);
            const auto result =
                client.Post("/v1/entries", {{"Idempotency-Key", key}}, entryBody("1.00"), "application/json");
            ASSERT_TRUE(result);
            if (result->status == 201) {
                acknowledged.insert(key);
            } else {
                ASSERT_EQ(result->status, 503) << result->body;
                sawUnavailable = true;
            }
        }
        ASSERT_TRUE(sawUnavailable);
        EXPECT_EQ(server.waitForExit(), 1);
    }
    ASSERT_FALSE(acknowledged.empty());

    ServerProcess restarted(args(), log());
    const int port = restarted.waitUntilListening();
    ASSERT_GT(port, 0);
    std::set<std::string> recovered;
    for (const json& entry : allEntries(port)) {
        recovered.insert(entry.at("idempotency_key").get<std::string>());
    }
    EXPECT_EQ(recovered, acknowledged);
    EXPECT_EQ(restarted.terminate(), 0);
}

// Clients post keyed entries without pause, retrying a key until it is
// acknowledged -- through connection failures, timeouts, and 503s -- while
// the server is SIGKILLed and restarted on the same port, repeatedly.
// Afterwards every key is in the ledger exactly once, as the entry its
// client was told about, and the books balance.
TEST_F(ServerProcessTest, KilledUnderLoadEveryKeyIsPostedExactlyOnce) {
    constexpr int kClients = 16;  // enough that kills land in the middle of large batches (group commit)
    constexpr int kKeysPerClient = 15;
    constexpr int kKills = 4;
    constexpr int kKeys = kClients * kKeysPerClient;

    auto server = std::make_unique<ServerProcess>(args(), log());
    const int port = server->waitUntilListening();
    ASSERT_GT(port, 0);
    addStandardAccounts(port);

    struct Acknowledgement {
        long long id;
        int status;
        std::string amount;
        std::string recordedAt;
    };
    std::mutex mutex;
    std::map<std::string, Acknowledgement> acknowledged;
    std::atomic<int> acknowledgedCount{0};
    std::atomic<int> failedAttempts{0};
    std::atomic<int> replays{0};
    std::atomic<bool> gaveUp{false};

    std::vector<std::thread> clients;
    for (int c = 0; c < kClients; ++c) {
        clients.emplace_back([&, c] {
            httplib::Client client = clientFor(port);
            for (int i = 0; i < kKeysPerClient && !gaveUp; ++i) {
                const std::string key = "c" + std::to_string(c) + "-" + std::to_string(i);
                const std::string amount = std::to_string(c * kKeysPerClient + i + 1) + ".00";
                const auto deadline = Clock::now() + std::chrono::seconds(60);
                while (true) {
                    const auto result =
                        client.Post("/v1/entries", {{"Idempotency-Key", key}}, entryBody(amount), "application/json");
                    if (result && (result->status == 201 || result->status == 200)) {
                        const json body = json::parse(result->body);
                        if (result->status == 200) {
                            ++replays;
                        }
                        const std::lock_guard<std::mutex> lock(mutex);
                        acknowledged[key] = Acknowledgement{body.at("id").get<long long>(), result->status, amount,
                                                            body.at("recorded_at").get<std::string>()};
                        ++acknowledgedCount;
                        break;
                    }
                    if (result && result->status != 503) {
                        ADD_FAILURE() << key << ": unexpected status " << result->status << " " << result->body;
                        gaveUp = true;
                        return;
                    }
                    ++failedAttempts;  // no answer, or 503: the outcome is unknown, so retry the same key
                    if (Clock::now() > deadline) {
                        ADD_FAILURE() << key << ": never acknowledged";
                        gaveUp = true;
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
        });
    }

    for (int kill = 1; kill <= kKills && !gaveUp; ++kill) {
        const int threshold = kill * kKeys / (kKills + 1);
        while (acknowledgedCount.load() < threshold && !gaveUp) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        server->kill();  // SIGKILL: no cleanup, requests in flight cut off mid-way
        server = std::make_unique<ServerProcess>(args(port), log());
        ASSERT_EQ(server->waitUntilListening(), port) << "restart " << kill << " could not rebind its port";
    }
    for (std::thread& client : clients) {
        client.join();
    }
    ASSERT_FALSE(gaveUp);
    ASSERT_EQ(acknowledged.size(), static_cast<std::size_t>(kKeys));

    const std::vector<json> entries = allEntries(port);
    EXPECT_EQ(entries.size(), static_cast<std::size_t>(kKeys));
    // Recorded times strictly increase in posting order, across four
    // crashes and restarts (fixed-width, so they compare as strings).
    for (std::size_t i = 1; i < entries.size(); ++i) {
        EXPECT_LT(entries[i - 1].at("recorded_at").get<std::string>(), entries[i].at("recorded_at").get<std::string>())
            << "entries " << i << " and " << i + 1;
    }
    std::map<std::string, json> byKey;
    for (const json& entry : entries) {
        const std::string key = entry.at("idempotency_key").get<std::string>();
        EXPECT_TRUE(byKey.emplace(key, entry).second) << key << " posted twice";
    }
    long long totalCents = 0;
    for (const auto& [key, ack] : acknowledged) {
        const auto it = byKey.find(key);
        ASSERT_NE(it, byKey.end()) << key << " was acknowledged but is not in the ledger";
        EXPECT_EQ(it->second.at("id").get<long long>(), ack.id) << key;
        EXPECT_EQ(it->second.at("lines")[0].at("debit"), ack.amount) << key;
        EXPECT_EQ(it->second.at("recorded_at"), ack.recordedAt) << key;  // the time it was told survived the kills
        totalCents += std::stoll(ack.amount) * 100;
    }

    httplib::Client client = clientFor(port);
    const auto balance = client.Get("/v1/trial-balance");
    ASSERT_TRUE(balance);
    const json trial = json::parse(balance->body);
    const std::string expected = std::to_string(totalCents / 100) + ".00";
    EXPECT_EQ(trial.at("total_debits"), expected);
    EXPECT_EQ(trial.at("total_credits"), expected);
    EXPECT_EQ(server->terminate(), 0);

    // The kills interrupted real traffic: some attempts got no answer and
    // were retried (a lost reply is then answered by a replay).
    EXPECT_GT(failedAttempts.load(), 0);
    std::cout << "[ info ] " << kKills << " kills, " << failedAttempts.load() << " failed attempts retried, "
              << replays.load() << " answered by replay\n";
}

} // namespace

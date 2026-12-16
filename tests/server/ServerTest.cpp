// The API over real HTTP: the server's own behaviour (JSON errors from the
// HTTP layer, body limits, headers), concurrent clients, and a graceful
// stop under load.

#include "ledgercore/server/Server.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "ledgercore/domain/Currency.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/server/Api.h"
#include "ledgercore/service/LedgerService.h"

#include "TestPlatform.h"

namespace {

namespace fs = std::filesystem;
using ledgercore::domain::Currency;
using ledgercore::persistence::DataDirectory;
using ledgercore::server::Api;
using ledgercore::server::Server;
using ledgercore::server::ServerOptions;
using ledgercore::service::LedgerService;
using nlohmann::json;

std::string saleBody(const std::string& amount) {
    return json{{"date", "2026-03-01"},
                {"description", "Sale"},
                {"lines", json::array({json{{"account", "1000"}, {"debit", amount}},
                                       json{{"account", "4000"}, {"credit", amount}}})}}
        .dump();
}

class ServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_server");
        service_ = std::make_unique<LedgerService>(DataDirectory::open(root_ / "ledger", Currency("USD")));
        api_ = std::make_unique<Api>(*service_);
    }

    void TearDown() override {
        stop();
        api_.reset();
        service_.reset();
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    void start(ServerOptions options = {}) {
        options.port = 0;
        server_ = std::make_unique<Server>(*api_, options);
        port_ = server_->bind();
        thread_ = std::thread([this] { server_->run(); });
    }

    void stop() {
        if (server_) {
            server_->stop();
            thread_.join();
            server_.reset();
        }
    }

    httplib::Client client() const {
        httplib::Client c("127.0.0.1", port_);
        c.set_connection_timeout(5);
        c.set_read_timeout(10);
        return c;
    }

    static httplib::Headers keyed(const std::string& key) { return {{"Idempotency-Key", key}}; }

    void addStandardAccounts() {
        httplib::Client c = client();
        for (const auto& [code, type] : std::vector<std::pair<std::string, std::string>>{{"1000", "asset"},
                                                                                         {"4000", "revenue"}}) {
            const auto result =
                c.Post("/v1/accounts", json{{"code", code}, {"name", code}, {"type", type}}.dump(), "application/json");
            ASSERT_TRUE(result);
            ASSERT_EQ(result->status, 201);
        }
    }

    fs::path root_;
    std::unique_ptr<LedgerService> service_;
    std::unique_ptr<Api> api_;
    std::unique_ptr<Server> server_;
    std::thread thread_;
    int port_ = 0;
};

TEST_F(ServerTest, ServesTheApiOverHttp) {
    start();
    ASSERT_GT(port_, 0);
    addStandardAccounts();
    httplib::Client c = client();

    const auto health = c.Get("/healthz");
    ASSERT_TRUE(health);
    EXPECT_EQ(health->status, 200);
    EXPECT_EQ(health->get_header_value("Content-Type"), "application/json");
    EXPECT_EQ(health->get_header_value("Cache-Control"), "no-store");
    EXPECT_EQ(json::parse(health->body), json({{"status", "ok"}}));

    const auto posted = c.Post("/v1/entries", keyed("order-1"), saleBody("12.50"), "application/json");
    ASSERT_TRUE(posted);
    EXPECT_EQ(posted->status, 201);
    EXPECT_EQ(posted->get_header_value("Location"), "/v1/entries/1");
    const auto replayed = c.Post("/v1/entries", keyed("order-1"), saleBody("12.50"), "application/json");
    ASSERT_TRUE(replayed);
    EXPECT_EQ(replayed->status, 200);
    EXPECT_EQ(replayed->get_header_value("Idempotent-Replayed"), "true");
    EXPECT_EQ(replayed->body, posted->body);

    // Query strings and percent-encoded paths reach the API decoded.
    const auto page = c.Get("/v1/entries?after=0&limit=1");
    ASSERT_TRUE(page);
    EXPECT_EQ(json::parse(page->body).at("entries").size(), 1u);
    const auto account = c.Get("/v1/accounts/%31000");
    ASSERT_TRUE(account);
    EXPECT_EQ(json::parse(account->body).at("code"), "1000");

    const auto wrongMethod = c.Delete("/v1/entries");
    ASSERT_TRUE(wrongMethod);
    EXPECT_EQ(wrongMethod->status, 405);
    EXPECT_EQ(wrongMethod->get_header_value("Allow"), "GET, POST");
}

TEST_F(ServerTest, ABodyOverTheLimitIsRefusedWithAJsonError) {
    ServerOptions options;
    options.maxBodyBytes = 1024;
    start(options);
    httplib::Client c = client();
    const auto result = c.Post("/v1/entries", keyed("big"), std::string(4096, ' ') + saleBody("1.00"), "application/json");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, 413);
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_EQ(json::parse(result->body).at("error").at("code"), "payload_too_large");
    EXPECT_EQ(service_->read([](const LedgerService::View& view) { return view.ledger.postedEntries().size(); }), 0u);
}

// Clients race to post the same keyed entries, retrying as a client that
// timed out would, while others read reports. Every key must be posted
// exactly once, and every retry must see that same entry.
TEST_F(ServerTest, ConcurrentClientsPostEachKeyExactlyOnce) {
    start();
    addStandardAccounts();
    constexpr int kKeys = 40;
    constexpr int kWriters = 6;
    constexpr int kReaders = 2;

    std::mutex mutex;
    std::map<std::string, std::vector<std::pair<int, long long>>> outcomes;  // key -> (status, id)
    std::atomic<bool> writing{true};
    std::atomic<int> readerFailures{0};

    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
            httplib::Client c = client();
            std::vector<int> order(kKeys);
            for (int i = 0; i < kKeys; ++i) {
                order[static_cast<std::size_t>(i)] = i;
            }
            std::shuffle(order.begin(), order.end(), std::mt19937(static_cast<unsigned>(7 + w)));
            for (const int i : order) {
                const std::string key = "key-" + std::to_string(i);
                const auto result =
                    c.Post("/v1/entries", keyed(key), saleBody(std::to_string(i + 1) + ".00"), "application/json");
                const std::lock_guard<std::mutex> lock(mutex);
                if (result) {
                    outcomes[key].emplace_back(result->status, json::parse(result->body).value("id", -1LL));
                } else {
                    outcomes[key].emplace_back(-1, -1);
                }
            }
        });
    }
    for (int r = 0; r < kReaders; ++r) {
        threads.emplace_back([&] {
            httplib::Client c = client();
            while (writing.load()) {
                const auto result = c.Get("/v1/trial-balance");
                if (!result || result->status != 200) {
                    ++readerFailures;
                    continue;
                }
                const json balance = json::parse(result->body);
                if (balance.at("total_debits") != balance.at("total_credits")) {
                    ++readerFailures;
                }
            }
        });
    }
    for (int i = 0; i < kWriters; ++i) {
        threads[static_cast<std::size_t>(i)].join();
    }
    writing = false;
    for (std::size_t i = kWriters; i < threads.size(); ++i) {
        threads[i].join();
    }

    EXPECT_EQ(readerFailures.load(), 0);
    ASSERT_EQ(outcomes.size(), static_cast<std::size_t>(kKeys));
    std::set<long long> ids;
    for (const auto& [key, attempts] : outcomes) {
        ASSERT_EQ(attempts.size(), static_cast<std::size_t>(kWriters)) << key;
        const auto created = std::count_if(attempts.begin(), attempts.end(), [](const auto& a) { return a.first == 201; });
        const auto replayed = std::count_if(attempts.begin(), attempts.end(), [](const auto& a) { return a.first == 200; });
        EXPECT_EQ(created, 1) << key;
        EXPECT_EQ(replayed, kWriters - 1) << key;
        for (const auto& attempt : attempts) {
            EXPECT_EQ(attempt.second, attempts.front().second) << key;
        }
        ids.insert(attempts.front().second);
    }
    EXPECT_EQ(ids.size(), static_cast<std::size_t>(kKeys));
    EXPECT_EQ(service_->read([](const LedgerService::View& view) { return view.ledger.postedEntries().size(); }),
              static_cast<std::size_t>(kKeys));
}

// stop() under load: whatever was posted was acknowledged, and nothing
// acknowledged was lost -- the requests in flight complete, the rest are
// refused before they change anything.
TEST_F(ServerTest, StoppingUnderLoadAcknowledgesExactlyWhatWasPosted) {
    start();
    addStandardAccounts();
    std::atomic<int> created{0};
    std::atomic<int> otherStatuses{0};
    std::atomic<bool> go{true};
    std::vector<std::thread> clients;
    for (int t = 0; t < 4; ++t) {
        clients.emplace_back([&, t] {
            httplib::Client c = client();
            for (int i = 0; go.load(); ++i) {
                const auto result = c.Post("/v1/entries", keyed("t" + std::to_string(t) + "-" + std::to_string(i)),
                                           saleBody("1.00"), "application/json");
                if (!result) {
                    return;  // the server has stopped
                }
                if (result->status == 201) {
                    ++created;
                } else {
                    ++otherStatuses;
                }
            }
        });
    }
    while (created.load() < 20) {
        std::this_thread::yield();
    }
    stop();
    go = false;
    for (std::thread& t : clients) {
        t.join();
    }
    EXPECT_EQ(otherStatuses.load(), 0);
    EXPECT_EQ(service_->read([](const LedgerService::View& view) { return view.ledger.postedEntries().size(); }),
              static_cast<std::size_t>(created.load()));
}

TEST_F(ServerTest, StopBeforeRunReturnsAtOnceAndStopIsIdempotent) {
    ServerOptions options;
    options.port = 0;
    Server server(*api_, options);
    ASSERT_GT(server.bind(), 0);
    server.stop();
    server.run();  // returns: already stopped
    server.stop();
}

TEST_F(ServerTest, BindingAPortInUseFails) {
    start();
    ServerOptions options;
    options.port = port_;
    Server second(*api_, options);
    EXPECT_THROW(second.bind(), std::runtime_error);
}

} // namespace

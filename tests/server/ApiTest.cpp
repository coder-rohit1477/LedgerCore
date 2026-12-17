// The HTTP API without sockets: routing, validation, idempotency,
// reversals, reports, and error mapping, against a real data directory.

#include "ledgercore/server/Api.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "ledgercore/domain/Currency.h"
#include "ledgercore/persistence/DataDirectory.h"
#include "ledgercore/service/LedgerService.h"

#include "TestPlatform.h"

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

namespace {

namespace fs = std::filesystem;
using ledgercore::domain::Currency;
using ledgercore::persistence::DataDirectory;
using ledgercore::server::Api;
using ledgercore::server::HttpRequest;
using ledgercore::server::HttpResponse;
using ledgercore::service::LedgerService;
using nlohmann::json;

struct Result {
    int status = 0;
    json body;
    std::map<std::string, std::string> headers;

    std::string header(const std::string& name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
    std::string errorCode() const { return body.at("error").at("code").get<std::string>(); }
};

json saleBody(const std::string& date, const std::string& amount, const std::string& description = "Sale") {
    return json{{"date", date},
                {"description", description},
                {"lines", json::array({json{{"account", "1000"}, {"debit", amount}},
                                       json{{"account", "4000"}, {"credit", amount}}})}};
}

class ApiTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = ledgercore::testsupport::makeUniqueTempDirectory("ledgercore_api");
        open();
    }

    void TearDown() override {
        api_.reset();
        service_.reset();
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    void open() {
        service_ = std::make_unique<LedgerService>(DataDirectory::open(root_ / "ledger", Currency("USD")));
        api_ = std::make_unique<Api>(*service_);
    }

    void reopen() {
        api_.reset();
        service_.reset();
        open();
    }

    Result send(HttpRequest request) const {
        const HttpResponse response = api_->handle(request);
        Result result;
        result.status = response.status;
        result.body = json::parse(response.body);  // every response is JSON
        for (const auto& [name, value] : response.headers) {
            result.headers[name] = value;
        }
        return result;
    }

    Result get(const std::string& path, std::map<std::string, std::string> query = {}) const {
        HttpRequest request;
        request.method = "GET";
        request.path = path;
        request.query = std::move(query);
        return send(std::move(request));
    }

    Result postRaw(const std::string& path, std::string body, std::optional<std::string> key = std::nullopt,
                   std::optional<std::string> contentType = std::string("application/json")) const {
        HttpRequest request;
        request.method = "POST";
        request.path = path;
        request.body = std::move(body);
        request.idempotencyKey = std::move(key);
        request.contentType = std::move(contentType);
        return send(std::move(request));
    }

    Result post(const std::string& path, const json& body, std::optional<std::string> key = std::nullopt) const {
        return postRaw(path, body.dump(), std::move(key));
    }

    Result call(const std::string& method, const std::string& path) const {
        HttpRequest request;
        request.method = method;
        request.path = path;
        return send(std::move(request));
    }

    void addStandardAccounts() const {
        ASSERT_EQ(post("/v1/accounts", {{"code", "1000"}, {"name", "Cash"}, {"type", "asset"}}).status, 201);
        ASSERT_EQ(post("/v1/accounts", {{"code", "4000"}, {"name", "Sales"}, {"type", "revenue"}}).status, 201);
    }

    std::size_t entryCount() const { return get("/v1/entries").body.at("entries").size(); }

    fs::path root_;
    std::unique_ptr<LedgerService> service_;
    std::unique_ptr<Api> api_;
};

TEST_F(ApiTest, HealthAndReadiness) {
    const Result health = get("/healthz");
    EXPECT_EQ(health.status, 200);
    EXPECT_EQ(health.body, json({{"status", "ok"}}));
    const Result ready = get("/readyz");
    EXPECT_EQ(ready.status, 200);
    EXPECT_EQ(ready.body, json({{"status", "ready"}}));
}

TEST_F(ApiTest, AccountsAreAddedListedAndFetched) {
    const Result cash = post("/v1/accounts", {{"code", "1000"}, {"name", "Cash"}, {"type", "asset"}});
    EXPECT_EQ(cash.status, 201);
    EXPECT_EQ(cash.header("Location"), "/v1/accounts/1000");
    EXPECT_EQ(cash.body, json({{"code", "1000"},
                               {"name", "Cash"},
                               {"type", "asset"},
                               {"parent", nullptr},
                               {"group", false},
                               {"balance", "0.00"}}));
    ASSERT_EQ(post("/v1/accounts", {{"code", "4000"}, {"name", "Sales"}, {"type", "revenue"}}).status, 201);

    // A child takes its parent's type.
    const Result petty = post("/v1/accounts", {{"code", "1100"}, {"name", "Petty cash"}, {"parent", "1000"}});
    EXPECT_EQ(petty.status, 201);
    EXPECT_EQ(petty.body.at("type"), "asset");
    EXPECT_EQ(petty.body.at("parent"), "1000");

    const Result list = get("/v1/accounts");
    EXPECT_EQ(list.status, 200);
    EXPECT_EQ(list.body.at("currency"), "USD");
    std::vector<std::string> codes;
    for (const json& account : list.body.at("accounts")) {
        codes.push_back(account.at("code").get<std::string>());
    }
    EXPECT_EQ(codes, (std::vector<std::string>{"1000", "1100", "4000"}));  // pre-order
    EXPECT_EQ(list.body.at("accounts")[0].at("group"), true);

    EXPECT_EQ(get("/v1/accounts/1100").body, petty.body);
    const Result missing = get("/v1/accounts/9999");
    EXPECT_EQ(missing.status, 404);
    EXPECT_EQ(missing.errorCode(), "not_found");
}

TEST_F(ApiTest, AccountCodesThatNeedEncodingAreAddressable) {
    const Result created = post("/v1/accounts", {{"code", "A/1+%"}, {"name", "Odd"}, {"type", "asset"}});
    ASSERT_EQ(created.status, 201);
    EXPECT_EQ(created.header("Location"), "/v1/accounts/A%2F1%2B%25");
    // The server hands the API a decoded path.
    EXPECT_EQ(get("/v1/accounts/A/1+%").body.at("code"), "A/1+%");
}

// The data directory's format cannot store a code with whitespace; it
// refuses it before logging anything, so this is a refusal (422), not an
// unknown outcome (503), and the service carries on.
TEST_F(ApiTest, AChangeTheFormatRefusesBeforeLoggingIsA422) {
    const Result refused = post("/v1/accounts", {{"code", "A 1"}, {"name", "Spaced"}, {"type", "asset"}});
    EXPECT_EQ(refused.status, 422);
    EXPECT_EQ(refused.errorCode(), "rejected");
    EXPECT_EQ(get("/readyz").status, 200);
    EXPECT_TRUE(get("/v1/accounts").body.at("accounts").empty());
}

TEST_F(ApiTest, AccountRequestsAreValidated) {
    addStandardAccounts();
    struct Case {
        json body;
        int status;
        std::string code;
    };
    const std::vector<Case> cases = {
        {{{"code", "1000"}, {"name", "Again"}, {"type", "asset"}}, 409, "account_exists"},
        {{{"code", "1200"}, {"name", "Orphan"}, {"parent", "9999"}}, 422, "unknown_account"},
        {{{"code", "1200"}, {"name", "Both"}, {"type", "asset"}, {"parent", "1000"}}, 400, "invalid_request"},
        {{{"code", "1200"}, {"name", "Neither"}}, 400, "invalid_request"},
        {{{"code", "1200"}, {"name", "Typo"}, {"type", "assets"}}, 400, "invalid_request"},
        {{{"code", ""}, {"name", "Empty"}, {"type", "asset"}}, 400, "invalid_request"},
        {{{"code", "1200"}, {"name", ""}, {"type", "asset"}}, 422, "rejected"},
        {{{"code", "1200"}, {"type", "asset"}}, 400, "invalid_request"},
        {{{"code", 1200}, {"name", "Number"}, {"type", "asset"}}, 400, "invalid_request"},
        {{{"code", "1200"}, {"name", "Extra"}, {"type", "asset"}, {"colour", "red"}}, 400, "invalid_request"},
    };
    for (const Case& c : cases) {
        const Result result = post("/v1/accounts", c.body);
        EXPECT_EQ(result.status, c.status) << c.body.dump();
        EXPECT_EQ(result.errorCode(), c.code) << c.body.dump();
    }
    EXPECT_EQ(get("/v1/accounts").body.at("accounts").size(), 2u);
}

TEST_F(ApiTest, AnEntryIsPostedOnceAndARetryReplaysIt) {
    addStandardAccounts();
    const Result first = post("/v1/entries", saleBody("2026-03-01", "12.50"), "order-1");
    ASSERT_EQ(first.status, 201) << first.body.dump();
    EXPECT_EQ(first.header("Location"), "/v1/entries/1");
    EXPECT_EQ(first.header("Idempotent-Replayed"), "");
    EXPECT_EQ(first.body.at("id"), 1);
    EXPECT_EQ(first.body.at("date"), "2026-03-01");
    EXPECT_EQ(first.body.at("description"), "Sale");
    EXPECT_EQ(first.body.at("kind"), "standard");
    EXPECT_EQ(first.body.at("idempotency_key"), "order-1");
    EXPECT_EQ(first.body.at("lines"), json::array({json{{"account", "1000"}, {"debit", "12.50"}},
                                                    json{{"account", "4000"}, {"credit", "12.50"}}}));
    EXPECT_FALSE(first.body.contains("reverses"));
    EXPECT_FALSE(first.body.contains("reversed_by"));
    // When the ledger recorded it: fixed-width RFC 3339 UTC, microseconds.
    const std::string recordedAt = first.body.at("recorded_at").get<std::string>();
    EXPECT_EQ(recordedAt.size(), std::string("2026-12-17T10:11:12.123456Z").size()) << recordedAt;
    EXPECT_EQ(recordedAt[10], 'T') << recordedAt;
    EXPECT_EQ(recordedAt[19], '.') << recordedAt;
    EXPECT_EQ(recordedAt.back(), 'Z') << recordedAt;

    // The client did not hear back and retries: the same entry (recorded
    // time included), not a new one.
    const Result retry = post("/v1/entries", saleBody("2026-03-01", "12.50"), "order-1");
    EXPECT_EQ(retry.status, 200);
    EXPECT_EQ(retry.header("Idempotent-Replayed"), "true");
    EXPECT_EQ(retry.body, first.body);

    // The same key for a different request is a client bug, not a retry.
    const Result reused = post("/v1/entries", saleBody("2026-03-01", "99.00"), "order-1");
    EXPECT_EQ(reused.status, 409);
    EXPECT_EQ(reused.errorCode(), "idempotency_key_reused");

    EXPECT_EQ(entryCount(), 1u);
    EXPECT_EQ(get("/v1/accounts/1000").body.at("balance"), "12.50");
    EXPECT_EQ(get("/v1/accounts/4000").body.at("balance"), "12.50");  // in its normal (credit) terms
}

TEST_F(ApiTest, MalformedEntryRequestsAreRejectedBeforeAnythingIsPosted) {
    addStandardAccounts();
    const json good = saleBody("2026-03-01", "12.50");
    json bothSides = good;
    bothSides["lines"][0]["credit"] = "1.00";
    json numberAmount = good;
    numberAmount["lines"][0]["debit"] = 12.5;
    json extraLineField = good;
    extraLineField["lines"][0]["memo"] = "x";
    json extraField = good;
    extraField["currency"] = "USD";
    json linesNotArray = good;
    linesNotArray["lines"] = "1000:12.50";
    json lineNotObject = good;
    lineNotObject["lines"][0] = "1000";
    json noLines = good;
    noLines.erase("lines");
    json noDate = good;
    noDate.erase("date");

    struct Case {
        std::string name;
        std::string body;
        std::optional<std::string> key;
    };
    const std::vector<Case> cases = {
        {"no key", good.dump(), std::nullopt},
        {"malformed key", good.dump(), std::string("has space")},
        {"empty key", good.dump(), std::string()},
        {"both sides", bothSides.dump(), "k"},
        {"amount as a JSON number", numberAmount.dump(), "k"},
        {"too many decimals", saleBody("2026-03-01", "12.505").dump(), "k"},
        {"not an amount", saleBody("2026-03-01", "twelve").dump(), "k"},
        {"amount out of range", saleBody("2026-03-01", "99999999999999999999.00").dump(), "k"},
        {"unknown line field", extraLineField.dump(), "k"},
        {"unknown field", extraField.dump(), "k"},
        {"lines not an array", linesNotArray.dump(), "k"},
        {"line not an object", lineNotObject.dump(), "k"},
        {"no lines", noLines.dump(), "k"},
        {"no date", noDate.dump(), "k"},
        {"malformed date", saleBody("2026-02-30", "1.00").dump(), "k"},
        {"date out of range", saleBody("1800-01-01", "1.00").dump(), "k"},
        {"not JSON", "{\"date\": ", "k"},
        {"not an object", "[1, 2]", "k"},
        {"deeply nested", std::string(20000, '[') + std::string(20000, ']'), "k"},
        {"not UTF-8", "{\"date\": \"\xff\"}", "k"},
    };
    for (const Case& c : cases) {
        const Result result = postRaw("/v1/entries", c.body, c.key);
        EXPECT_EQ(result.status, 400) << c.name;
        EXPECT_EQ(result.errorCode(), "invalid_request") << c.name;
    }

    const Result notJson = postRaw("/v1/entries", good.dump(), "k", std::string("text/plain"));
    EXPECT_EQ(notJson.status, 415);
    EXPECT_EQ(notJson.errorCode(), "unsupported_media_type");
    EXPECT_EQ(postRaw("/v1/entries", good.dump(), "k", std::nullopt).status, 415);
    EXPECT_EQ(postRaw("/v1/entries", good.dump(), "k", std::string("Application/JSON; charset=utf-8")).status, 201);
    EXPECT_EQ(entryCount(), 1u);
}

TEST_F(ApiTest, ARefusedEntryIs422AndLeavesItsKeyUnused) {
    addStandardAccounts();
    ASSERT_EQ(post("/v1/accounts", {{"code", "1100"}, {"name", "Petty cash"}, {"parent", "1000"}}).status, 201);
    json unbalanced = saleBody("2026-03-01", "12.50");
    unbalanced["lines"][1]["credit"] = "12.49";
    json unknownAccount = saleBody("2026-03-01", "12.50");
    unknownAccount["lines"][0]["account"] = "9999";
    json groupAccount = saleBody("2026-03-01", "12.50");  // 1000 is now a group
    json negative = saleBody("2026-03-01", "-12.50");

    EXPECT_EQ(post("/v1/entries", unbalanced, "k1").errorCode(), "unbalanced_entry");
    EXPECT_EQ(post("/v1/entries", unknownAccount, "k1").errorCode(), "unknown_account");
    EXPECT_EQ(post("/v1/entries", groupAccount, "k1").errorCode(), "invalid_posting_target");
    const Result refused = post("/v1/entries", negative, "k1");
    EXPECT_EQ(refused.status, 422);
    EXPECT_EQ(refused.errorCode(), "rejected");

    // A refused request does not use up its key.
    json valid = saleBody("2026-03-01", "12.50");
    valid["lines"][0]["account"] = "1100";
    EXPECT_EQ(post("/v1/entries", valid, "k1").status, 201);
}

TEST_F(ApiTest, EntriesAreListedAPageAtATime) {
    addStandardAccounts();
    for (int i = 1; i <= 5; ++i) {
        ASSERT_EQ(post("/v1/entries", saleBody("2026-03-01", std::to_string(i) + ".00"), "k" + std::to_string(i)).status,
                  201);
    }
    const auto ids = [](const Result& page) {
        std::vector<int> result;
        for (const json& entry : page.body.at("entries")) {
            result.push_back(entry.at("id").get<int>());
        }
        return result;
    };
    const Result first = get("/v1/entries", {{"limit", "2"}});
    EXPECT_EQ(ids(first), (std::vector<int>{1, 2}));
    EXPECT_EQ(first.body.at("next_after"), 2);
    const Result second = get("/v1/entries", {{"after", "2"}, {"limit", "2"}});
    EXPECT_EQ(ids(second), (std::vector<int>{3, 4}));
    const Result last = get("/v1/entries", {{"after", "4"}, {"limit", "2"}});
    EXPECT_EQ(ids(last), (std::vector<int>{5}));
    EXPECT_TRUE(last.body.at("next_after").is_null());
    EXPECT_EQ(ids(get("/v1/entries")), (std::vector<int>{1, 2, 3, 4, 5}));
    EXPECT_TRUE(get("/v1/entries", {{"after", "99"}}).body.at("entries").empty());

    for (const auto& query : std::vector<std::map<std::string, std::string>>{
             {{"limit", "0"}}, {{"limit", "1001"}}, {{"limit", "-1"}}, {{"after", "x"}}, {{"page", "2"}}}) {
        EXPECT_EQ(get("/v1/entries", query).status, 400) << query.begin()->first << "=" << query.begin()->second;
    }
}

TEST_F(ApiTest, AnEntryIsFetchedByIdAndOtherIdsAreNotFound) {
    addStandardAccounts();
    const Result posted = post("/v1/entries", saleBody("2026-03-01", "1.00"), "k");
    EXPECT_EQ(get("/v1/entries/1").body, posted.body);
    for (const std::string id : {"2", "0", "-1", "abc", "1.0", "99999999999999999999"}) {
        const Result result = get("/v1/entries/" + id);
        EXPECT_EQ(result.status, 404) << id;
        EXPECT_EQ(result.errorCode(), "not_found") << id;
    }
}

TEST_F(ApiTest, AnEntryIsReversedOnceAndARetryReplaysTheReversal) {
    addStandardAccounts();
    ASSERT_EQ(post("/v1/entries", saleBody("2026-03-01", "12.50"), "sale").status, 201);

    const json reversal = {{"date", "2026-03-02"}};
    const Result reversed = post("/v1/entries/1/reversal", reversal, "undo-sale");
    ASSERT_EQ(reversed.status, 201) << reversed.body.dump();
    EXPECT_EQ(reversed.header("Location"), "/v1/entries/2");
    EXPECT_EQ(reversed.body.at("reverses"), 1);
    EXPECT_EQ(reversed.body.at("description"), "Reversal of entry #1");
    EXPECT_EQ(reversed.body.at("lines"), json::array({json{{"account", "1000"}, {"credit", "12.50"}},
                                                       json{{"account", "4000"}, {"debit", "12.50"}}}));
    EXPECT_EQ(get("/v1/entries/1").body.at("reversed_by"), 2);
    EXPECT_EQ(get("/v1/accounts/1000").body.at("balance"), "0.00");

    const Result retry = post("/v1/entries/1/reversal", reversal, "undo-sale");
    EXPECT_EQ(retry.status, 200);
    EXPECT_EQ(retry.header("Idempotent-Replayed"), "true");
    EXPECT_EQ(retry.body.at("id"), 2);

    EXPECT_EQ(post("/v1/entries/1/reversal", reversal, "undo-again").errorCode(), "already_reversed");
    EXPECT_EQ(post("/v1/entries/2/reversal", reversal, "undo-undo").errorCode(), "invalid_reversal");
    EXPECT_EQ(post("/v1/entries/99/reversal", reversal, "undo-99").status, 404);
    EXPECT_EQ(post("/v1/entries/1/reversal", reversal).status, 400);  // no key

    ASSERT_EQ(post("/v1/entries", saleBody("2026-03-05", "1.00"), "later").status, 201);
    const Result early = post("/v1/entries/3/reversal", {{"date", "2026-03-04"}}, "undo-early");
    EXPECT_EQ(early.status, 422);
    EXPECT_EQ(early.errorCode(), "invalid_reversal");
    const Result described =
        post("/v1/entries/3/reversal", {{"date", "2026-03-05"}, {"description", "Refund"}}, "refund");
    EXPECT_EQ(described.body.at("description"), "Refund");
    EXPECT_EQ(entryCount(), 4u);
}

TEST_F(ApiTest, TheTrialBalanceBalancesAndCanBeTakenAsOfADate) {
    addStandardAccounts();
    ASSERT_EQ(post("/v1/entries", saleBody("2026-03-01", "12.50"), "a").status, 201);
    ASSERT_EQ(post("/v1/entries", saleBody("2026-04-01", "7.25"), "b").status, 201);

    const Result now = get("/v1/trial-balance");
    EXPECT_EQ(now.status, 200);
    EXPECT_EQ(now.body.at("currency"), "USD");
    EXPECT_TRUE(now.body.at("as_of").is_null());
    EXPECT_EQ(now.body.at("total_debits"), "19.75");
    EXPECT_EQ(now.body.at("total_credits"), "19.75");
    EXPECT_EQ(now.body.at("lines")[0], json({{"account", "1000"},
                                             {"name", "Cash"},
                                             {"type", "asset"},
                                             {"debit", "19.75"},
                                             {"credit", "0.00"}}));

    const Result march = get("/v1/trial-balance", {{"as_of", "2026-03-31"}});
    EXPECT_EQ(march.body.at("as_of"), "2026-03-31");
    EXPECT_EQ(march.body.at("total_debits"), "12.50");

    EXPECT_EQ(get("/v1/trial-balance", {{"as_of", "March"}}).status, 400);
    EXPECT_EQ(get("/v1/trial-balance", {{"asof", "2026-03-31"}}).status, 400);  // a typo is not ignored
}

TEST_F(ApiTest, UnknownPathsAre404AndWrongMethods405) {
    for (const std::string path : {"/", "/nope", "/v1", "/v2/entries", "/v1/accounts/", "/v1/entries/1/undo",
                                   "/v1/entries/1/reversal/x", "/healthz/x"}) {
        const Result result = get(path);
        EXPECT_EQ(result.status, 404) << path;
        EXPECT_EQ(result.errorCode(), "not_found") << path;
    }
    struct Case {
        std::string method;
        std::string path;
        std::string allow;
    };
    for (const Case& c : std::vector<Case>{{"DELETE", "/v1/entries", "GET, POST"},
                                           {"PUT", "/v1/accounts", "GET, POST"},
                                           {"POST", "/healthz", "GET"},
                                           {"POST", "/v1/trial-balance", "GET"},
                                           {"DELETE", "/v1/entries/1", "GET"},
                                           {"GET", "/v1/entries/1/reversal", "POST"}}) {
        const Result result = call(c.method, c.path);
        EXPECT_EQ(result.status, 405) << c.method << " " << c.path;
        EXPECT_EQ(result.errorCode(), "method_not_allowed");
        EXPECT_EQ(result.header("Allow"), c.allow) << c.method << " " << c.path;
    }
    EXPECT_EQ(get("/healthz", {{"verbose", "1"}}).status, 400);
}

TEST_F(ApiTest, TextRoundTripsExactlyThroughTheLedgerAndARestart) {
    const std::string name = "Caf\xC3\xA9 \"till\" \\ \xE2\x9C\x93";
    const std::string description = "Line one\nline \"two\"\twith \\ and \xF0\x9F\x92\xB8";
    ASSERT_EQ(post("/v1/accounts", {{"code", "1000"}, {"name", name}, {"type", "asset"}}).status, 201);
    ASSERT_EQ(post("/v1/accounts", {{"code", "4000"}, {"name", "Sales"}, {"type", "revenue"}}).status, 201);
    const Result posted = post("/v1/entries", saleBody("2026-03-01", "1.00", description), "k");
    ASSERT_EQ(posted.status, 201);

    reopen();
    EXPECT_EQ(get("/v1/accounts/1000").body.at("name"), name);
    EXPECT_EQ(get("/v1/entries/1").body, posted.body);
    EXPECT_EQ(post("/v1/entries", saleBody("2026-03-01", "1.00", description), "k").status, 200);  // still a replay
}

// recorded_at is fixed-width at the edges formatUtc() shortens -- midnight
// and whole seconds -- so values always sort as strings.
TEST_F(ApiTest, RecordedTimesAreFixedWidthEvenAtMidnightAndOnWholeSeconds) {
    api_.reset();
    service_.reset();
    auto now = std::make_shared<std::chrono::system_clock::time_point>();
    const auto at = [](std::int64_t seconds) {
        return std::chrono::system_clock::time_point{} + std::chrono::seconds(seconds);
    };
    *now = at(1780963200);  // 2026-06-09T00:00:00Z
    service_ = std::make_unique<LedgerService>(
        DataDirectory::open(root_ / "clocked", Currency("USD"), [now] { return *now; }));
    api_ = std::make_unique<Api>(*service_);
    addStandardAccounts();

    std::vector<std::string> recorded;
    for (const std::int64_t seconds : {1780963200LL, 1780963200LL, 1781000000LL}) {
        *now = at(seconds);
        const Result posted =
            post("/v1/entries", saleBody("2026-06-09", "1.00"), "k" + std::to_string(recorded.size()));
        ASSERT_EQ(posted.status, 201) << posted.body.dump();
        recorded.push_back(posted.body.at("recorded_at").get<std::string>());
    }
    EXPECT_EQ(recorded, (std::vector<std::string>{"2026-06-09T00:00:00.000000Z", "2026-06-09T00:00:00.000001Z",
                                                  "2026-06-09T10:13:20.000000Z"}));
}

#ifndef _WIN32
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

TEST_F(ApiTest, AfterALogFailureTheOutcomeIsUnknownAndEveryRequestIs503) {
    addStandardAccounts();
    ASSERT_EQ(post("/v1/entries", saleBody("2026-03-01", "1.00"), "before").status, 201);
    const auto logSize = static_cast<rlim_t>(fs::file_size(root_ / "ledger" / "wal-00000000000000000001"));
    {
        const ScopedFileSizeLimit limit(logSize + 10);  // fails partway through the next record
        const Result lost = post("/v1/entries", saleBody("2026-03-02", "2.00"), "lost");
        EXPECT_EQ(lost.status, 503);
        EXPECT_EQ(lost.errorCode(), "unavailable");
        EXPECT_NE(lost.body.at("error").at("message").get<std::string>().find("same Idempotency-Key"),
                  std::string::npos);
    }
    EXPECT_EQ(get("/readyz").status, 503);
    EXPECT_EQ(get("/healthz").status, 200);  // alive, but not ready
    EXPECT_EQ(get("/v1/accounts").errorCode(), "unavailable");
    EXPECT_EQ(post("/v1/entries", saleBody("2026-03-02", "2.00"), "lost").status, 503);

    // After a restart the retry is safe: the torn record was never durable,
    // so the entry is made now, exactly once.
    reopen();
    EXPECT_EQ(get("/readyz").status, 200);
    EXPECT_EQ(post("/v1/entries", saleBody("2026-03-02", "2.00"), "lost").status, 201);
    EXPECT_EQ(post("/v1/entries", saleBody("2026-03-02", "2.00"), "lost").status, 200);
    EXPECT_EQ(entryCount(), 2u);
}
#endif

} // namespace

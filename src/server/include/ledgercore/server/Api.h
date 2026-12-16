#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ledgercore/service/LedgerService.h"

namespace ledgercore::server {

// One HTTP request, as the API sees it: independent of any HTTP library,
// so the whole API -- routing, validation, error mapping -- is tested
// without a socket.
struct HttpRequest {
    std::string method;  // "GET", "POST", ...
    std::string path;    // decoded, without the query string
    std::map<std::string, std::string> query;
    std::optional<std::string> contentType;     // the Content-Type header
    std::optional<std::string> idempotencyKey;  // the Idempotency-Key header
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string body;  // always JSON
    std::vector<std::pair<std::string, std::string>> headers;  // besides Content-Type
};

// The ledger's JSON-over-HTTP API, version 1 (see docs in README):
//
//   GET  /healthz                      the process is up
//   GET  /readyz                       it is serving (503 once it is not)
//   GET  /v1/accounts                  the chart, with balances
//   POST /v1/accounts                  add an account
//   GET  /v1/accounts/{code}           one account
//   POST /v1/entries                   post an entry       (Idempotency-Key)
//   GET  /v1/entries?after=&limit=     the journal, a page at a time
//   GET  /v1/entries/{id}              one entry
//   POST /v1/entries/{id}/reversal     reverse an entry    (Idempotency-Key)
//   GET  /v1/trial-balance?as_of=      a trial balance
//
// Requests are strict: unknown fields and query parameters, a missing
// Idempotency-Key on a posting, and amounts written as JSON numbers are
// all rejected (400), because each silently ignored mistake would post
// or report something other than what the client meant. Amounts are
// exact decimal strings ("12.50"), never binary floating point.
//
// Errors are {"error": {"code": ..., "message": ...}}: 400 a malformed
// request, 404 nothing at that path, 405 wrong method, 409 a conflict
// with the ledger's state (a reused key, an existing account, an entry
// already reversed), 415 not JSON, 422 a well-formed change the ledger
// refuses (unbalanced, unknown account, closed period, ...), 503 the
// service has stopped (or a change's outcome is unknown: retry it with
// the same key once the server is back), 500 anything else, with no
// internal detail.
//
// Thread-safe: any number of threads may call handle() at once.
class Api {
public:
    // log receives one line per internal (500) error; may be empty.
    explicit Api(service::LedgerService& service, std::function<void(const std::string&)> log = {});

    // Never throws for a request: every failure becomes an error response.
    HttpResponse handle(const HttpRequest& request) const;

private:
    HttpResponse route(const HttpRequest& request) const;

    service::LedgerService& service_;
    std::function<void(const std::string&)> log_;
};

} // namespace ledgercore::server

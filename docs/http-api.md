# HTTP API

`ledgercore-server` serves a data directory over HTTP/JSON. Built with `-DLEDGERCORE_BUILD_SERVER=ON`.

## Running the server

```sh
cmake -S . -B build -DLEDGERCORE_BUILD_SERVER=ON
cmake --build build
./build/src/server/ledgercore-server --data-dir ./books            # http://127.0.0.1:8080
```

Options: `--currency <ISO code>` (for a new directory, default `USD`), `--host <address>` (default `127.0.0.1`; the API has no authentication, so binding wider is a deliberate choice, behind an authenticating proxy), `--port <n>` (`0` picks a free port; the chosen one is printed as `listening on http://...`), `--threads <n>` (default 8; postings that arrive together share a sync, but only as many as there are threads, so set it to the expected number of concurrent writers). One line per request goes to stderr. Exit codes: `0` stopped by SIGINT/SIGTERM, `1` a failure, `2` a usage error.

```sh
curl -s -X POST localhost:8080/v1/accounts -H 'Content-Type: application/json' \
     -d '{"code": "1000", "name": "Cash", "type": "asset"}'
curl -s -X POST localhost:8080/v1/accounts -H 'Content-Type: application/json' \
     -d '{"code": "4000", "name": "Sales", "type": "revenue"}'
curl -s -X POST localhost:8080/v1/entries -H 'Content-Type: application/json' -H 'Idempotency-Key: order-1001' \
     -d '{"date": "2026-03-02", "description": "Order 1001",
          "lines": [{"account": "1000", "debit": "12.50"}, {"account": "4000", "credit": "12.50"}]}'
# {"date":"2026-03-02","description":"Order 1001","id":1,"idempotency_key":"order-1001","kind":"standard",
#  "lines":[{"account":"1000","debit":"12.50"},{"account":"4000","credit":"12.50"}],
#  "recorded_at":"2026-12-17T09:41:07.123456Z"}                                            -> 201 Created
# The same request again -> 200, the same body, and Idempotent-Replayed: true
curl -s 'localhost:8080/v1/trial-balance?as_of=2026-12-31'
```

| Endpoint | |
|---|---|
| `GET /healthz` | the process is up (`200`) |
| `GET /readyz` | it is serving (`200`), or has stopped after a log failure (`503`) |
| `GET /v1/accounts` | the chart in pre-order, each account with its `balance` (in its normal-balance terms; a group's is its children's total) |
| `POST /v1/accounts` | `{"code", "name", "type"}` for a root account, or `{"code", "name", "parent"}` for a child (which takes its parent's type) → `201` |
| `GET /v1/accounts/{code}` | one account |
| `POST /v1/entries` | `{"date", "description", "lines": [{"account", "debit" \| "credit"}]}` with an `Idempotency-Key` header → `201` with `Location`, or `200` + `Idempotent-Replayed: true` for a retry |
| `GET /v1/entries?after=&limit=` | the journal in posting order, `limit` (1–1000, default 100) entries after entry `after`; `next_after` is the `after` for the next page, or `null` |
| `GET /v1/entries/{id}` | one entry, with `reverses` / `reversed_by` when it has them, and `recorded_at`: when the ledger recorded it, as fixed-width RFC 3339 UTC with microseconds (so values sort as strings), or `null` for an entry saved before times were recorded |
| `POST /v1/entries/{id}/reversal` | `{"date", "description"?}` with an `Idempotency-Key` header: posts the exact mirror of entry `id` |
| `GET /v1/trial-balance?as_of=` | the trial balance, cumulative or as of a date |

Dates are `YYYY-MM-DD`; amounts are decimal strings (`"12.50"`), never JSON numbers. Every response is JSON and `Cache-Control: no-store`. Errors are `{"error": {"code", "message"}}`:

| Status | `code` | Meaning |
|---|---|---|
| 400 | `invalid_request` | malformed: not JSON, a missing or mistyped field, an unknown field or query parameter, a bad date, amount, or key, no `Idempotency-Key` on a posting |
| 404 | `not_found` | no such endpoint, account, or entry |
| 405 | `method_not_allowed` | wrong method; `Allow` lists the right ones |
| 409 | `idempotency_key_reused`, `already_reversed`, `account_exists` | conflicts with the ledger's state |
| 413 | `payload_too_large` | body over 64 KiB |
| 415 | `unsupported_media_type` | body not sent as `application/json` |
| 422 | `unbalanced_entry`, `unknown_account`, `invalid_posting_target`, `period_closed`, `invalid_reversal`, `amount_out_of_range`, `rejected` | a well-formed change the ledger refuses; nothing changed, and the key is not used up |
| 503 | `unavailable` | the server has stopped serving; for a change, its outcome is unknown — retry with the same key once it is back |
| 500 | `internal` | anything else (details are logged, not returned) |

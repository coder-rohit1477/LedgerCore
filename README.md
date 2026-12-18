# LedgerCore

[![CI](https://github.com/coder-rohit1477/LedgerCore/actions/workflows/ci.yml/badge.svg)](https://github.com/coder-rohit1477/LedgerCore/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/coder-rohit1477/LedgerCore)](https://github.com/coder-rohit1477/LedgerCore/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

LedgerCore is a double-entry accounting engine in C++17, with a crash-safe
storage layer and an HTTP/JSON service on top. Every posting balances,
every acknowledged write survives a crash or power loss, and a client
can retry any request without posting twice.

It ships as a library, a command-line tool (`ledgercore`), and a server
(`ledgercore-server`).

## Quick start

### With Docker

```sh
git clone https://github.com/coder-rohit1477/LedgerCore.git
cd LedgerCore
docker build -t ledgercore .
docker run --rm -p 8080:8080 -v ledgercore-data:/data ledgercore
```

The server is now on `http://localhost:8080`. The ledger lives in the
`ledgercore-data` volume, so it survives restarts.

### From source

You need CMake 3.20 or newer and a C++17 compiler: GCC 13, Clang, Apple
Clang, or MSVC 2022. The first configure downloads GoogleTest and two
header-only libraries for the server, so it needs network access.

```sh
git clone https://github.com/coder-rohit1477/LedgerCore.git
cd LedgerCore
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DLEDGERCORE_BUILD_SERVER=ON
cmake --build build --parallel
ctest --test-dir build            # optional: runs the test suite (under a minute)
```

Start the server:

```sh
./build/src/server/ledgercore-server --data-dir ./books
```

Or run the guided demo in the CLI. It builds a chart of accounts, posts
entries, prints reports, and closes the year:

```sh
cd build && ./src/cli/ledgercore --script ../examples/demo.txt
```

### Try the API

These requests work against either the Docker container or the server you
built.

```sh
curl -X POST localhost:8080/v1/accounts -H 'Content-Type: application/json' \
     -d '{"code": "1000", "name": "Cash", "type": "asset"}'
curl -X POST localhost:8080/v1/accounts -H 'Content-Type: application/json' \
     -d '{"code": "4000", "name": "Sales", "type": "revenue"}'

# Post a sale. The Idempotency-Key makes the request safe to retry.
curl -i -X POST localhost:8080/v1/entries -H 'Content-Type: application/json' \
     -H 'Idempotency-Key: order-1001' \
     -d '{"date": "2026-03-02", "description": "Order 1001",
          "lines": [{"account": "1000", "debit": "12.50"},
                    {"account": "4000", "credit": "12.50"}]}'
```

The first `POST /v1/entries` returns `201 Created`. Send the exact same
request again and you get `200` with `Idempotent-Replayed: true`, and the
sale is not recorded twice. Then look at the books:

```sh
curl localhost:8080/v1/trial-balance
curl 'localhost:8080/v1/entries?limit=10'
```

All the endpoints are listed in [docs/http-api.md](docs/http-api.md), and
the CLI commands in [docs/cli.md](docs/cli.md).

## What's inside

- **Correct by construction.**
  - Money is an integer number of cents, and every arithmetic operation
    is checked for overflow.
  - An unbalanced journal entry cannot be constructed.
  - All changes to the ledger go through one validated path.
  - Balances are always recomputed from history, never stored.
- **Durable.** Each change is written to a write-ahead log and synced to
  disk before it is acknowledged.
  - Each log record has separate header and payload CRC32C checksums, so
    recovery can tell a torn final write from real corruption.
  - After a failed `fsync` the service stops instead of retrying.
- **Exactly-once.**
  - Idempotency keys are stored durably with each posting, so a retry
    after a crash or a lost reply returns the original posting.
  - Corrections are reversals, never edits.
- **Fast under concurrency.** Group commit shares one disk sync across
  all the writers waiting for it. At 64 concurrent clients that is
  8,035 durable postings per second, against 250 without it, with an
  8 ms median latency.
  [How it was measured](docs/benchmarks.md).
- **Tested hard.**
  - 963 tests, also run under AddressSanitizer, UndefinedBehaviorSanitizer
    and ThreadSanitizer.
  - 95% line coverage.
  - Crash tests that `kill -9` the real server under load.
  - An injected `fsync` failure.
  - libFuzzer on every input format.
  - CI on Linux and Windows.

## Documentation

| | |
|---|---|
| [Design](docs/design.md) | The main decisions, the alternatives rejected, and the failure model |
| [Benchmarks](docs/benchmarks.md) | Throughput and latency, how they were measured, and what measuring changed |
| [Architecture](docs/architecture.md) | Modules, layering, project structure, known limitations |
| [Features](docs/features.md) | Everything the engine does, area by area |
| [Accounting model](docs/accounting.md) | Sign conventions, closing entries, accounting periods, computed accounts |
| [CLI](docs/cli.md) | `ledgercore` commands, data directories, the demo walkthrough |
| [HTTP API](docs/http-api.md) | `ledgercore-server` options and endpoints |
| [Building and testing](docs/building.md) | Build options, using LedgerCore as a library, sanitizers, coverage, CI, fuzzing |
| [Changelog](CHANGELOG.md) | What changed in each release |

## Status

The current release is [1.2.0](https://github.com/coder-rohit1477/LedgerCore/releases/latest).
Within 1.x, these stay compatible:

- the installed library API;
- the CLI commands;
- the snapshot formats;
- the HTTP API under `/v1`.

LedgerCore is an engineering project, not certified accounting software.
It has one currency per ledger and no authentication: the server binds to
localhost by default and expects a proxy in front of it. The full list of
limits is in [docs/architecture.md](docs/architecture.md#known-limitations).

## License

[MIT](LICENSE)

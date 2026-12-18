# Changelog

All notable changes to LedgerCore. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions
follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

**What is stable within 1.x:**

- the installed engine API: the ten module libraries behind
  `LedgerCore::ledgercore`;
- the CLI command set;
- the snapshot formats;
- the HTTP API under `/v1`.

The `service`, `textinput`, and `server` libraries are internal and may
change.

## [Unreleased]

## [1.2.1] - 2026-12-18

**A Docker image, a shorter README, and a CLI fix.** The library API,
the HTTP API, and the snapshot and log formats are unchanged from 1.2.0.

### Added

- A `Dockerfile`: `docker build -t ledgercore .` and
  `docker run -p 8080:8080 -v ledgercore-data:/data ledgercore`.
  - It runs the server on port 8080, as a non-root user, with the data
    directory on a volume.
  - `docker stop` shuts the server down gracefully.

### Changed

- The README is now a short introduction with a quick start (Docker or
  from source) and an API walkthrough.
- The detailed reference moved, unchanged, to `docs/`: `architecture.md`,
  `features.md`, `accounting.md`, `cli.md`, `http-api.md`, and
  `building.md`.
- `docs/cli.md` gained a reference of every command and flag.

### Fixed

- `formula eval` now resolves computed accounts (`@Name`), with the same
  cycle, unknown-name and depth checks as `computed eval`. It used to fail
  with "no ComputedAccountResolver was supplied".

## [1.2.0] - 2026-12-18

**Durability, exactly-once postings, and an HTTP service.** This release
adds no breaking changes: every public API of 1.1.0 is kept, and every
snapshot 1.1.0 wrote still loads. Files that use the new features are
written in snapshot formats `v4` and `v5`, which 1.1.0 cannot read.

### Added

- **Crash-safe data directories** (`persistence::DataDirectory`, and
  `ledgercore --data-dir`). A ledger is kept as a snapshot plus a
  write-ahead log, and every change is durable before it returns.
  - Each log record carries two CRC32C checksums (header and payload), so
    a torn final write is removed and corruption is reported, never
    repaired.
  - Checkpoints are safe to interrupt at every step.
  - After a failed write or sync, the directory stops rather than
    retrying, and reopening recovers.
- **Validate before change.** `posting::prepare` / `posting::commit`, and
  `checkCan…` for every kind of change, so a change is checked completely
  before anything is logged.
- **Idempotency keys and reversals.**
  - A posting request may carry a key: a retry of the same request returns
    the original posting, and a different request with the same key is
    refused.
  - `posting::reversalOf` builds the exact mirror of a posting, which can
    be reversed once.
  - CLI: `post … --key`, `reverse`.
- **Recorded time.** Each posting records when the ledger accepted it,
  durably (`PostedJournalEntry::recordedAt()`). It never goes backwards,
  even when the clock does.
- **`ledgercore-server`**: an HTTP/JSON service over a data directory
  (`-DLEDGERCORE_BUILD_SERVER=ON`).
  - Accounts, postings (an `Idempotency-Key` is required), reversals, a
    paginated journal, and trial balances, plus `/healthz` and `/readyz`.
  - Strict input, everything bounded, loopback by default.
  - Graceful shutdown with a checkpoint; exits for a supervisor after a
    log failure.
- **Group commit** for data directories. Concurrent changes take turns in
  arrival order and share syncs; readers see only durable state and never
  wait for a sync. On the measured machine, 64 concurrent clients went
  from 250 to 8,035 durable postings per second.
- **Benchmarks** (`-DLEDGERCORE_BUILD_BENCHMARKS=ON`): Google Benchmark
  for the engine, and `ledgercore-loadgen` for durable throughput and
  latency. The method and results are in
  [`docs/benchmarks.md`](docs/benchmarks.md).
- **`docs/design.md`**: the design decisions, the alternatives rejected,
  and the failure model.
- **Fuzzing:** five libFuzzer targets over every input format
  (`-DLEDGERCORE_BUILD_FUZZERS=ON`, Clang).
- **Windows (MSVC) support**, in CI for `Release` and `Debug`.
- `ledgercore --version`.

### Changed

- **Durable snapshot saves.** The temporary file is synced before the
  rename, and the directory after it (`F_FULLFSYNC` on macOS,
  `FlushFileBuffers` on Windows), so a save survives power loss and not
  only a process crash.
- **Snapshot formats `v4`** (idempotency keys and reversal links) **and
  `v5`** (recorded times). As before, a file is written in the lowest
  version that can represent it, and all versions `v1`–`v5` load.
- **Timestamps that the loading platform cannot represent exactly are
  rejected** rather than rounded.

### Deprecated

- `PostedJournalEntry::postedAt()`: it is not durable, and changes across a
  load or a restart. Use `recordedAt()`.

### Verification

- **956 tests** with the server (960 with the benchmark smoke runs).
- **CI runs:**
  - GCC `Release` with `strace` checks of the sync order;
  - ASan, UBSan and LeakSanitizer;
  - ThreadSanitizer;
  - coverage with a floor (95.3% of lines);
  - clang-tidy;
  - libFuzzer on every input format;
  - MSVC.
- **Crash tests** `SIGKILL` the real CLI and server under load, and an
  injected sync failure proves a failed sync is never retried.

## [1.1.0] - 2026-10-04

### Added

- The installable, relocatable CMake package:
  `find_package(LedgerCore CONFIG REQUIRED)` and `LedgerCore::ledgercore`.

No change to engine behaviour, public APIs, or the snapshot format.

## [1.0.1] - 2026-10-04

### Added

- The MIT License.

No code changes from 1.0.0.

## [1.0.0] - 2026-10-04

The first release: a C++17 double-entry accounting engine and the
`ledgercore` CLI.

- **Engine:** accounts, journal entries, the ledger, posting, trial
  balances, the formula language and computed accounts, the balance sheet
  and income statement, closing entries, accounting periods, journal
  queries, and versioned text snapshots.
- **Tests and CI:** 734 tests. CI runs GCC `Release`, GCC with ASan,
  UBSan and LeakSanitizer, and clang-tidy.

[Unreleased]: https://github.com/coder-rohit1477/LedgerCore/compare/v1.2.1...HEAD
[1.2.1]: https://github.com/coder-rohit1477/LedgerCore/compare/v1.2.0...v1.2.1
[1.2.0]: https://github.com/coder-rohit1477/LedgerCore/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/coder-rohit1477/LedgerCore/compare/v1.0.1...v1.1.0
[1.0.1]: https://github.com/coder-rohit1477/LedgerCore/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/coder-rohit1477/LedgerCore/releases/tag/v1.0.0

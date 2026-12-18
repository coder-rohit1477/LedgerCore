# LedgerCore

[![CI](https://github.com/coder-rohit1477/LedgerCore/actions/workflows/ci.yml/badge.svg)](https://github.com/coder-rohit1477/LedgerCore/actions/workflows/ci.yml)

A modular C++17 double-entry accounting engine built around exact monetary arithmetic, immutable domain objects, explicit accounting invariants, a strictly layered architecture, deterministic reporting, and a test suite mapped directly to accounting properties.

## At a glance

A double-entry accounting engine in C++17, with a crash-safe storage
layer and a concurrent HTTP service on top. Four problems it solves, with
the evidence for each:

| Problem | How | Evidence |
|---|---|---|
| **The books are never wrong** | Exact integer money with overflow checks. One mutation path (`posting::prepare` checks everything, then `commit` applies). Balances are always re-derived from history, never stored. | Property tests of the accounting identities; an allocation-failure harness that fails every allocation of every operation and checks that nothing changed |
| **An acknowledged change is never lost** | A write-ahead log with two CRC32C checksums per record (to tell a torn write from corruption). Changes are synced before they are acknowledged. Crash-only after any I/O failure, and a failed `fsync` is never retried. | Real processes `SIGKILL`ed under load; `strace` in CI checks the order of writes and syncs |
| **Retries post exactly once** | Idempotency keys stored durably with each posting, and compared with the whole request. Corrections are reversals, never deletes. | The server killed four times while 16 clients retry: every key posted exactly once |
| **Throughput without weaker guarantees** | Group commit: FIFO turns, a leader that writes and syncs each batch once, and readers that see only durable state | **8,035 durable postings/s at 64 clients, 32× the baseline**, with an 8 ms median ([benchmarks](docs/benchmarks.md)) |

**Verified by:**

- 960 tests, run with ASan, UBSan and TSan;
- coverage of `src/` measured in CI, with a floor (95% of lines);
- mutation checks of the concurrency code;
- five libFuzzer targets;
- GCC, Clang and MSVC builds, with warnings as errors.

**Read next:**

- [`docs/design.md`](docs/design.md): every major decision, the
  alternatives rejected, and the failure model;
- [`docs/benchmarks.md`](docs/benchmarks.md): how throughput was
  measured, and what measuring changed.

## 1. Overview

LedgerCore is a from-scratch double-entry bookkeeping engine: a Chart of Accounts, balanced Journal Entries, a Ledger, a Posting Engine, Trial Balance snapshots (cumulative, as-of, and period-scoped), a small formula language for computed accounts, and Balance Sheet / Income Statement reporting — plus a text snapshot format for saving and reloading a session, and two front ends that drive it: a command-line interface (`ledgercore`) and an optional HTTP/JSON server (`ledgercore-server`).

It was designed as a reusable accounting *engine* rather than a single application: every accounting fact — an account, a journal entry, a posted balance, a report line — has exactly one authoritative representation and exactly one place where the rules governing it are enforced. Normal-balance sign conventions, balance checks, and overflow handling each exist in one location and are reused everywhere they're needed, rather than being re-derived per module.

The domain/ledger/posting/trialbalance/formula/computed/reporting core has no dependency on any presentation or storage layer. Three layers sit on top of it: `persistence` (save/load of a whole session to a versioned text snapshot, and data directories that make every change durable as it is made, through a write-ahead log), `cli` (an interactive REPL and a `--script` batch mode), and the HTTP/JSON server (`ledgercore-server`, built with `LEDGERCORE_BUILD_SERVER=ON`), which serves one ledger to many concurrent clients, binds to loopback (`127.0.0.1`) by default, and requires an `Idempotency-Key` header on every posting and reversal.

This is a systems-design and testing-focused portfolio project. It is **not** production banking or accounting software, and makes no claim to regulatory compliance, multi-currency conversion, tax handling, or any other capability real accounting software would require.

**Status:** latest release: version 1.1.0 (git tag `v1.1.0`). 1.1.0 adds the installable, exported CMake package — `find_package(LedgerCore CONFIG REQUIRED)` and `LedgerCore::ledgercore` ([Using LedgerCore as a Library](#using-ledgercore-as-a-library)) — with no change to engine behaviour, public APIs, or the snapshot format. `main` has unreleased changes since that tag: the HTTP/JSON server (`ledgercore-server`), snapshot formats `v4` and `v5` (not yet declared stable), and the deprecation of `PostedJournalEntry::postedAt()`. Released under the [MIT License](LICENSE). The public engine APIs, the CLI command set, and the snapshot formats `v1`–`v3` are considered stable as of 1.0. To see the whole system in a few minutes, build it and run the [demo walkthrough](#11-demo-walkthrough).

## 2. Engineering Highlights

Each item below is backed by the test suite or CI in this repository unless marked as a measurement.

- **Exact money.** `Money` is `std::int64_t` minor units, never floating point; every arithmetic operation is overflow-checked before it executes, including `INT64_MIN` negation. Formulas use exact `Rational` arithmetic.
- **Double-entry invariants.** A `JournalEntry` cannot be constructed unbalanced; posting is the only way to change a `Ledger`, and `posting::prepare` validates everything before `posting::commit` mutates anything; every generated Trial Balance verifies `totalDebits == totalCredits`; the Balance Sheet identity is checked across randomized posting sequences.
- **Determinism.** Reports are ordered by account code, never by hash-map order; save → load → save is byte-identical (tested, and checked again by the demo); a closing entry's timestamp is persisted identically on every platform.
- **Exception safety.** Posting, closing, adding accounts, and defining computed accounts are all-or-nothing. A dedicated test binary replaces the global allocator and re-runs each operation with every one of its allocations failing in turn, checking that no observable state changed.
- **Persistence through the front door.** Loading a snapshot rebuilds the session by replaying every journal entry through `posting::post`, so a hand-edited file is held to exactly the rules live callers are; a failed load never yields a partial session.
- **Crash-safe data directories.** With `--data-dir`, every change is checked, appended to a write-ahead log and synced to stable storage, and only then made visible — so a change is reported only once it would survive a crash or power loss, and a rejected change is never logged. Each log record has separate header and payload CRC32C checksums, so a torn final record (a change never reported as made) is told apart from corruption; checkpoints swap in a new snapshot and an empty log, and are safe to interrupt at every step. An end-to-end test drives the real CLI and `SIGKILL`s it 25 times, mid-command and mid-checkpoint, checking that every acknowledged change survives; `strace` in CI checks that every append is synced, and that a change is synced before it returns.
- **Exactly-once postings: idempotency keys and reversals.** A posting request may carry an idempotency key: retrying it — after a timeout, a lost reply, or a crash — returns the original entry instead of posting twice, and the same key with a *different* request is refused rather than silently answered. A retry is answered without being logged, since it changes nothing. A second crash test retries every post whose reply a `SIGKILL` cut off — deliberately covering a request lost before it arrived, a reply lost after the post was logged, and kills at random points — and requires *every* entry sent to be in the journal exactly once. Posted entries are never edited: a correction is a reversal, the exact mirror of the original, linked to it, reversible at most once, and — like every other rule — re-checked when a snapshot or log is replayed.
- **Durable transaction time.** Every posting records when the ledger recorded it, besides its business date: the question an audit asks of a backdated entry. The time is read once, before the change is logged, and logged with it, so a crash and replay reproduce it exactly; it never goes backwards (an NTP step back still yields strictly increasing times, and the engine refuses an earlier one even from a hand-edited file); and it is truncated to microseconds, which every platform's clock represents exactly, so a directory written on Linux loads on macOS. Entries saved before this have an unknown time, never an invented one.
- **Group commit.** Concurrent changes take turns in arrival order (a ledger needs one order of postings) and share syncs: while one sync runs, the changes that arrive queue up, and the next sync makes them all durable at once — 8,035 durable postings per second at 64 clients against 250 before, with a flat 8 ms median, on the [measured machine](docs/benchmarks.md). Each change is checked against every change before it, durable or not, using a private working copy of the ledger; readers see a second copy that the leader of each sync brings up to date by replaying the newly durable records with the same code a restart uses to recover, so what is served is what a crash would recover. Measuring the first version found that on APFS a write to a file waits for an `F_FULLFSYNC` of it in progress, which is why only the leader writes to the log (one write per batch).
- **A concurrent HTTP/JSON service.** `ledgercore-server` serves the ledger to many clients at once, sharing syncs between them (above); reads run in parallel and never wait for a sync, because the exclusive lock covers only the in-memory step after changes are durable. Postings require an `Idempotency-Key`, so every client retry is safe; amounts are exact decimal strings, and unknown fields, unknown query parameters, and JSON numbers for money are rejected rather than ignored. Everything is bounded (worker threads, queued connections, body size, timeouts), it binds to loopback by default, and a failed log write takes it out of service (503) until a restart recovers. ThreadSanitizer runs the whole suite in CI, including clients racing to post the same keys over real sockets; removing any one lock makes it fail. An end-to-end test `SIGKILL`s the real server four times while clients post and retry, restarting it on the same port: every key ends up posted exactly once, as the entry its client was told about — including the requests whose entry was durable but whose reply the kill cut off, which the retry gets back as a replay (and which, without keys, become duplicates: that mutation fails the test).
- **Bounded adversarial input.** Explicit limits on chart depth, formula depth, computed-evaluation depth, and closing-entry count (see [Resource Limits](#resource-limits-and-complexity)) turn hostile snapshots and formulas into ordinary errors instead of unbounded recursion or quadratic hangs.
- **Verification.** 960 tests, including two that build and run an external project against the installed (and relocated) CMake package. CI on every push: GCC 13 `Release`, plus `strace` checks that every save syncs the file, renames it, then syncs the directory, that every write-ahead log append is synced before the next, and that each data directory change made by one caller at a time is written and synced before it returns; GCC `Debug` with AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer; GCC `Debug` with ThreadSanitizer; line and branch coverage of `src/` with gcov (95% of lines, 99% of functions, 87% of branches, with a floor that fails CI); clang-tidy 18 with any finding fatal; MSVC (Visual Studio 2022) on Windows, `Release` and `Debug`. The same suite is also run locally on macOS with AppleClang, in `Release` and under ASan/UBSan. Project targets build with zero warnings under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion`.

**Benchmarks** ([`bench/`](bench/), results and method in [`docs/benchmarks.md`](docs/benchmarks.md)) are reproducible: Google Benchmark for the engine's in-memory costs, and a closed-loop load generator for durable throughput and latency with 1–64 concurrent clients. The baseline, on an Apple M5 with `F_FULLFSYNC`:

- The engine validates and applies a posting in 0.2–0.4 µs; making it durable takes 4 ms. The baseline topped out at about **250 durable postings per second whatever the number of clients**, because each posting held the write lock through its own sync, and it found a fairness bug: called directly from several threads, `LedgerService::submit` let one thread keep the write lock while others completed **no** postings for over 6 seconds (`std::mutex` promises no fairness).
- Group commit fixed both: **8,035 postings per second at 64 clients (32×)**, 7,335 over HTTP, with the median flat at two syncs (8 ms) from 4 to 64 clients and every client getting an even share. A single client still pays one sync per posting: it has no one to share with.

Earlier measurements of larger workloads (one machine — Apple M5, 16 GB, AppleClang 21, `Release` — using an ad-hoc timing harness that is not part of this repository; indicative only, not a guarantee):

| Workload | Time |
|---|---|
| Post 1,000,000 two-line entries | ~0.25 s |
| As-of Trial Balance over those 1M entries (full replay) | ~11–16 ms |
| Journal query by account over 1M entries | ~17 ms |
| Save the 1M-entry session (65 MB snapshot) / load it (full replay through posting) | ~0.2 s / ~0.62 s |
| Chart of 100,000 leaf accounts: Trial Balance / load | ~13 ms / ~26 ms |
| 100,000 entries with 1,000 closing entries: post / load | ~1.25 s / ~0.52 s |
| 5.3 MB snapshot of 40,000 alternating closing entries (adversarial) | rejected in < 0.05 s at the closing-entry cap |
| Account tree 100,000 levels deep (adversarial) | rejected at depth 1,001 |

## 3. Key Features

### Accounting Domain
- Chart of Accounts with hierarchical (tree) accounts
- Leaf vs. group account distinction — only leaf accounts can be posted to
- AccountType inheritance — a child account always inherits its parent's type
- Chart-wide unique AccountCode enforcement
- Bounded tree depth (`ChartOfAccounts::kMaxDepth`, 1000 levels); every whole-tree operation is iterative, so stack use never grows with depth
- System-assigned, stable AccountId identity, distinct from AccountCode
- An account with posting history can never become a group account: child accounts are added only through the ledger-aware `posting::addChildAccount` (the raw `ChartOfAccounts` operation is private)

### Money
- Exact integer minor-unit representation (`std::int64_t`, never `double`/`float`)
- Currency-safe arithmetic — operations across mismatched currencies throw
- Overflow detection on every arithmetic operation, checked before it executes
- Explicit `INT64_MIN` handling, including safe negation
- No floating-point accounting arithmetic anywhere in the codebase

### Journal Entries
- Balanced double-entry validation (`totalDebits == totalCredits`, enforced at construction)
- Currency consistency across all lines of one entry
- Immutable entries — no path to a partially-valid or later-mutated `JournalEntry`
- Debit/credit lines with strictly positive amounts

### Ledger & Posting
- Validate-then-commit posting: every fallible check runs before any Ledger mutation
- Atomic failure — a rejected posting leaves the Ledger completely unchanged
- Normal-balance-signed balances via one shared sign convention
- Append-only posted-entry history
- A single, explicit posting boundary (`posting::commit`, which `posting::post` calls) — nothing else can mutate a `Ledger`
- Two-step posting for callers that must act in between (e.g. a write-ahead log): `posting::prepare` runs every check and returns a `PreparedPosting` without changing anything; `posting::commit` applies it and cannot fail for a business reason. `post` is `prepare` then `commit`
- Stale preparations are refused: `ChartOfAccounts` and `Ledger` each expose a `revision()` that increases on every successful change, and `commit` rejects a `PreparedPosting` if either moved on since `prepare` (e.g. a target leaf that has since gained a child), for a different chart or ledger, or one already committed
- A `commit` that fails on allocation leaves both the Ledger and the `PreparedPosting` intact, so the same commit can be retried
- Idempotency keys (`ledger::IdempotencyKey`, 1–128 characters of `A-Z a-z 0-9 - _ . :`): `posting::submit` posts a request at most once — the same key with the same request (entry and reversal link) returns the earlier `PostingId` as a replay and changes nothing, even if the request would now be rejected (e.g. its period has since closed); the same key with a different request throws `IdempotencyKeyReusedException`. A rejected request does not use its key up. Keys never expire: the ledger keeps every posting anyway, and a late retry posting twice would cost far more than one key per entry
- Reversals: posted entries are never edited or deleted. `posting::reversalOf` builds the mirror of a posting (same lines, same order, each on the other side), posted with `PostingMetadata::reverses` set; `prepare` requires the original to exist, not be reversed already, and be neither a closing entry nor a reversal, and the reversal to be its exact mirror dated no earlier — so a posting and its reversal always net to zero. A reversal may be dated in a later open period, which is how an entry in a closed period is corrected
- Recorded times: `PostingMetadata::recordedAt` is when the ledger recorded a posting (transaction time), as opposed to the entry's business `date`. The engine records exactly what it is given and never reads a clock; front ends stamp it with `Ledger::nextRecordedAt(now)` — the clock truncated to microseconds, but strictly after the latest recorded time — and `prepare` refuses a time earlier than `Ledger::latestRecordedAt()`. `PostedJournalEntry::recordedAt()` is `std::nullopt` when unknown; the old `postedAt()` (the time the object was created in the current process, so not durable) is deprecated
- `Ledger::findPosting`, `findByIdempotencyKey`, and `reversalOf` answer in O(1); the key and reversal indexes are updated inside `commit`'s strong exception guarantee

### Trial Balance
- Cumulative Trial Balance (`generate`)
- As-of Trial Balance (`generateAsOf`) — balances as of a cutoff instant
- Period Trial Balance (`generateForPeriod`) — activity within `[start, end)`
- Deterministic ordering by ascending AccountCode
- Leaf accounts only, including zero-activity accounts
- `totalDebits == totalCredits` verified on every generated Trial Balance

### Formula Engine
- Hand-written lexer and recursive-descent parser
- A small AST (literal, account reference, computed-account reference, unary/binary expression)
- Exact `Rational` arithmetic — never floating point
- Explicit dimensional rules for mixing `Money` and scalar values
- Overflow checking throughout
- Deterministic evaluation given the same AST and resolver
- Bounded nesting (`formula::kMaxFormulaDepth`, 128 levels), so adversarially deep input fails with a syntax error instead of exhausting the stack
- Documented reference grammar: `-` and `.` are valid account-code characters, so `#1000-1` names account `1000-1`; subtraction after a reference needs whitespace (`#1000 - 1`) — see [§8](#8-formula--computed-account-example)

### Computed Accounts
- `@name`-style computed-account references, resolved against a registry
- Recursive dependency resolution, including diamond dependencies — each computed account is evaluated at most once per evaluation (per-call memoization), so diamonds cost linear time
- Bounded total evaluation depth across nested references (`ComputedAccountRegistry::kMaxEvaluationDepth`)
- Cycle detection with a reported dependency path
- Deterministic evaluation
- Read-only with respect to the Ledger — evaluating a computed account never posts or mutates it

### Financial Reporting
- Balance Sheet (Assets / Liabilities / Equity); the identity that holds is `Assets == Liabilities + Equity + Net Income`, where Net Income is whatever has not yet been closed, and the CLI prints that unclosed net income and the total alongside the Balance Sheet
- Income Statement (Revenue / Expenses / Net Income), reporting operating activity — closing entries are excluded, so closing a period never erases its income statement
- Immutable snapshots derived from an already-generated Trial Balance
- Accounting-equation correctness verified by tests across randomized posting sequences

### Closing Entries & Retained Earnings
- `closing::closeTemporaryAccounts` closes every Revenue and Expense balance into a designated Equity (retained-earnings) account through one balanced closing journal entry, posted through `posting::post` — see [§6](#closing-entries-and-retained-earnings)
- Invalid targets (non-Equity, group, unknown) and empty closes are rejected before the Ledger is touched
- Repeated closing is decided by the journal itself — no hidden "closed" flag

### Accounting Periods & Period Locking
- Accounting periods are `[start, end)` business-date ranges owned by the `Ledger`, with a one-way `Open → Closed` lifecycle
- `posting::post` rejects any entry — standard or closing — whose business date falls inside a closed period, before touching the Ledger
- Overlapping or duplicate periods are rejected; adjacent periods and gaps are allowed
- Locking never changes a balance, a posted entry, or any report — see [§7](#accounting-periods-and-period-locking)

### Journal History Queries
- `journalquery::findJournalEntries(ledger, query)` returns posted journal entries matching an immutable `JournalQuery`: business-date range (`[start, end)`), account involvement (any debit or credit line), and kind (all / standard only / closing only), combined with AND
- Results keep the Ledger's posting order and are lifetime-safe copies; querying is read-only — see [§7](#journal-history-queries-1)

### Persistence
- Versioned, deterministic, line-oriented text snapshot: `LEDGERCORE-SNAPSHOT v1`, `v2` when it contains a closing entry, `v3` when it defines accounting periods, `v4` when a posting has an idempotency key or reverses another, `v5` when a posting has a recorded time — always the lowest version that can represent the session
- AccountCode is the persisted account identity; AccountIds are regenerated on load
- Money written as exact integer minor units; strings quoted and escaped
- Journal entries are replayed on load through `JournalEntry::create` / `createClosing` and `posting::post` — never written into a Ledger directly
- Closing entries are written as `CLOSING` records (same layout as `ENTRY`) under a `v2` header; a snapshot without closing entries is still written byte-for-byte as `v1`
- Accounting periods are written as `PERIOD <start-ns> <end-ns> OPEN|CLOSED` records under a `v3` header, after every journal entry
- Posting metadata is written at the end of an `ENTRY`/`CLOSING` line as `KEY <key>` then `REVERSES <posting id>` under a `v4` header; a posting id is the entry's position in the journal, which loading reproduces, and loading re-checks both through `posting::prepare`, so a hand-edited file cannot reuse a key or forge a reversal. A recorded time follows as `AT <nanoseconds>` under a `v5` header, and loading refuses one earlier than the posting before it. All five versions load; `v1`–`v3` files carrying metadata, and `v1`–`v4` files carrying a recorded time, are rejected. Data directories and the CLI record a time with every posting, so what they save is `v5`
- All-or-nothing load: a malformed or invalid file throws and never yields a partial session
- Atomic, durable save: write a temporary file, flush it to stable storage (`fsync`; `F_FULLFSYNC` on macOS; `FlushFileBuffers` on Windows), rename it over the target, then sync the directory so the rename survives power loss too
- Supported journal-entry dates: `[1900-01-01T00:00:00Z, 2200-01-01T00:00:00Z)`; out-of-range dates are rejected on save, on load, and by the CLI, never clamped
- Data directories (`persistence::DataDirectory`): a snapshot plus a write-ahead log of every change since — `snapshot-N` (the ledger after changes 1..N), `wal-(N+1)`, and a `LOCK` held while open. Each change is checked (`checkCan…` / `posting::prepare`, throwing exactly what the change would), encoded as one snapshot-format record, appended and synced, then made; opening replays the log over the newest snapshot. The directory owns the ledger and exposes it read-only, so nothing changes it except through the log
- Write-ahead log: little-endian records with a header CRC32C and a payload CRC32C. A torn final record is removed on open; any other damage, a missing range of changes, or a logged change that cannot be replayed is reported as corruption and nothing is repaired. A failed write or sync is never retried (Linux may already have dropped the unwritten pages): the directory refuses changes until reopened
- `checkpoint()` writes a snapshot of the current change, starts an empty log, and removes the files they supersede; opening completes a checkpoint interrupted at any step
- Timestamps are stored in nanoseconds and loaded exactly or not at all: a timestamp finer than the loading platform's clock (microseconds on macOS, 100 ns with MSVC, nanoseconds on Linux) is rejected rather than rounded, since rounding could move an entry or period bound across a day, period, or as-of boundary. Microsecond-aligned timestamps — including every CLI date and closing entry — load on every supported platform

### Command-Line Interface
- `ledgercore` with no arguments starts an interactive REPL; `ledgercore --script <file>` runs commands from a file; `ledgercore --version` prints the version
- `ledgercore --data-dir <dir>` (with or without `--script`) keeps the ledger in a data directory: every change is durable once it is reported, and the next run recovers it. `checkpoint` compacts the log; `load` is refused, since the directory is the ledger
- Commands: `account`, `post`, `reverse`, `trial-balance`, `balance-sheet`, `income-statement`, `formula eval`, `computed`, `close`, `period`, `journal`, `save`, `load`, `checkpoint`, `exit`
- `post ... --key <key>` makes a post safe to retry: a retry prints `entry #N was already posted with key '<key>'; nothing changed` and succeeds. `reverse <entry> --date <date> [--description <text>] [--key <key>]` posts the reversal of a journal entry; `journal` marks each entry's `key`, `reverses #N`, and `reversed by #N`
- Dates are `YYYY-MM-DD` (UTC midnight), validated against real calendar days and the supported range
- `load` replaces the whole session atomically; a failed load leaves the current session untouched

### HTTP/JSON Server
- `ledgercore-server --data-dir <dir>` serves a data directory over HTTP (built with `-DLEDGERCORE_BUILD_SERVER=ON`); see [Running the Server](#running-the-server) for the API
- Accounts, postings (`Idempotency-Key` required; a retry is answered `200` with `Idempotent-Replayed: true`), reversals, a paginated journal, and trial balances, with `/healthz` and `/readyz` for supervisors
- Concurrent: any number of reads in parallel with changes, which take turns in arrival order and share syncs (group commit); durable before acknowledged, exactly as the CLI's data directories
- SIGINT/SIGTERM stop it gracefully (requests in flight complete, then a checkpoint); a write-ahead log failure stops it with exit code 1, for a supervisor to restart it

### Period Accounting
- Validated, half-open `Period` type: `[start, end)`
- As-of reporting (single cutoff) and period-activity reporting (start/end range)
- Business-date-based `JournalEntry` filtering — never posting order
- A whole `JournalEntry` is included or excluded as one unit; its lines are never split across a boundary

## 4. Architecture

The reasons behind the persistence, concurrency, and API design — with the alternatives rejected and the failure model — are in [`docs/design.md`](docs/design.md).

Modules form strict layers; each one depends only on modules in lower rows (arrows may skip rows), and every module also uses `domain` directly:

```
 cli · server
  │   cli          ─► persistence, reporting, closing, journalquery, textinput
  │                   (the ledgercore executable: REPL / --script, parsing, formatting)
  │   server       ─► service, textinput, trialbalance
  │                   (optional: the HTTP/JSON API and the ledgercore-server executable)
  │
 service · textinput
  │   service      ─► persistence, closing (a data directory shared safely between threads)
  │   textinput    ─► persistence         (text input both front ends parse the same way)
  │
 persistence    snapshots, write-ahead log, data directories ─► posting, computed
  │
 reporting · closing · computed · journalquery
  │   reporting    ─► trialbalance        (Balance Sheet, Income Statement)
  │   closing      ─► posting, trialbalance (closing entries into retained earnings)
  │   computed     ─► ledger, formula     (@name accounts; read-only)
  │   journalquery ─► ledger              (journal history queries)
  │
 posting · trialbalance · formula
  │   posting      ─► ledger              (the only way to mutate a Ledger)
  │   trialbalance ─► ledger              (cumulative / as-of / period projections)
  │   formula      ─► domain              (lexer, parser, AST, exact evaluator)
  │
 ledger         posted-state truth: balances, journal history, accounting periods
  │
 domain         Account, ChartOfAccounts, Money, Currency, JournalEntry, Period, NormalBalance
```

`domain` depends on nothing but the C++ standard library, and a lower layer never depends on, includes, or links against a higher one. The only upward *names* are two forward-declared `friend` grants used for access control: `Ledger` admits only `posting::commit` to mutate it, and `ChartOfAccounts` admits only `posting::addChildAccount` to attach child accounts. Neither includes a higher-layer header or links a higher-layer library. This graph is verified against the CMake target links and the `#include` graph, not assumed from design intent.

Why the layers look this way:

- **`posting` is the single mutation choke point.** Every balance change — live, from `closing`, or replayed by `persistence` — goes through `posting::post` — `posting::prepare`, which runs every check, then `posting::commit`, which changes the Ledger only if neither the chart nor the Ledger changed in between. Ledger-level rules (known leaf accounts only, matching currency, period locks, closing-entry completeness) are enforced in one place and cannot be bypassed; balance itself is guaranteed earlier, since an unbalanced `JournalEntry` cannot be constructed.
- **`domain::NormalBalance` is the only sign authority.** `isDebitNormal` / `signedEffect` / `debitCreditPresentation` define debit/credit polarity once; `posting`, `trialbalance`, `reporting`, and `closing` all reuse them, and computed `#code` references read the balances they produced.
- **`persistence` reconstructs state through normal posting.** A snapshot stores the chart, journal history, accounting periods, and computed definitions — never balances. Loading replays history through the public APIs, so balances are always re-derived and a hand-edited file faces the same rules as a live caller.
- **Reports consume trial-balance state.** Balance Sheet and Income Statement are built from an already-generated `TrialBalance`, so every report agrees with the trial balance it came from; nothing is cached.
- **Computed accounts are read-only.** They resolve `#code` balances from the `Ledger` and never post; the formula engine sees only two narrow resolver interfaces.
- **Journal queries return copies.** Results stay valid after later postings and cannot be used to alter history.
- **Resource limits sit at the input boundaries** — chart construction, formula parsing, computed evaluation, and closing-entry posting — the places a snapshot or formula can drive unbounded recursion or work (see [Resource Limits](#resource-limits-and-complexity)).

`closing` is its own module because it needs both `posting` (to post the closing entry) and `trialbalance` (to read as-of balances), and `posting` must not depend on `trialbalance`.

`persistence` reconstructs a session only through the engine's public APIs (chart construction, `posting::addChildAccount`, `JournalEntry::create`, `posting::post`, `ComputedAccountRegistry::define`). `cli` owns one session (chart, ledger, computed registry) and translates text commands into those same APIs.

## 5. Module Responsibilities

| Module | Responsibility | Dependencies |
|---|---|---|
| `domain` | Accounting primitives and invariants: `Account`, `ChartOfAccounts`, `Money`, `Currency`, `JournalEntry`, `Period`, and the single normal-balance sign convention | none (project-internal) |
| `ledger` | Posted-state truth: one signed balance per account, an append-only history of posted entries with their idempotency keys and reversal links, and the accounting periods that govern which dates accept new postings | `domain` |
| `posting` | The only component aware of both `JournalEntry` and `ChartOfAccounts`; validates and posts entries into a `Ledger`, answers retried requests by idempotency key, and builds and checks reversals | `domain`, `ledger` |
| `trialbalance` | Cumulative / as-of / period-scoped snapshot projections of a `ChartOfAccounts` + `Ledger` pair | `domain`, `ledger` |
| `formula` | A small expression language (lexer, parser, AST, evaluator) over `Money` and exact `Rational` scalars | `domain` |
| `computed` | `@name` computed-account definitions, dependency resolution, and cycle detection, built on the formula engine | `domain`, `ledger`, `formula` |
| `reporting` | Balance Sheet and Income Statement, derived from an already-generated Trial Balance | `domain`, `trialbalance` |
| `closing` | Closing entries: closes Revenue/Expense balances into a retained-earnings Equity account through one posted closing entry | `domain`, `ledger`, `posting`, `trialbalance` |
| `journalquery` | Read-only, deterministic filtering of posted journal history (date range, account, entry kind) | `domain`, `ledger` |
| `persistence` | Versioned text snapshot save/load of a whole session (chart, journal history with keys and reversal links, computed definitions, accounting periods), replaying history through `posting`; crash-safe data directories (a snapshot plus a write-ahead log, checkpoints, recovery) | `domain`, `ledger`, `posting`, `computed`, `formula` |
| `service` | A ledger in a data directory, safe to share between threads: changes in arrival order sharing syncs (group commit, in `persistence`), reads in parallel and never blocked by a sync, crash-only on a log failure. The layer the server is built on; internal (not installed) | `persistence`, `closing` |
| `textinput` | The text-to-domain translations both front ends share (dates, decimal amounts, account types), so the CLI and the server accept exactly the same input; internal | `domain`, `persistence` |
| `server` | Optional (`LEDGERCORE_BUILD_SERVER`). The HTTP/JSON API as a protocol-independent `Api` (request in, response out — tested without sockets), its HTTP/1.1 adapter (cpp-httplib), and the `ledgercore-server` executable | `service`, `textinput`, `trialbalance`; cpp-httplib and nlohmann/json, header-only, pinned by SHA-256 |
| `cli` | The `ledgercore` executable: REPL and `--script` modes, input parsing, report formatting, session ownership | `persistence`, `reporting` (and the rest transitively) |

## 6. Accounting Model

Each `AccountType` has a normal balance side — the side on which activity increases that account's balance:

| Account Type | Normal Balance | Increases On |
|---|---|---|
| Asset | Debit | Debit |
| Expense | Debit | Debit |
| Liability | Credit | Credit |
| Equity | Credit | Credit |
| Revenue | Credit | Credit |

In short: **Asset / Expense accounts are debit-positive; Liability / Equity / Revenue accounts are credit-positive.**

`Ledger` stores exactly one signed `Money` balance per `AccountId`, expressed under this normal-balance convention (`domain::signedEffect`) — not as a raw debit-minus-credit total. Because different accounts can have opposite normal-balance polarity, the raw signed balances stored in the `Ledger` do **not** sum to zero across all accounts; a balanced journal entry does not imply a zero-sum of stored `Ledger` balances.

What *is* guaranteed is the Trial Balance invariant: `TrialBalance` converts each account's signed `Ledger` balance back into a debit/credit presentation (`domain::debitCreditPresentation`, the exact inverse of `signedEffect`), and every `TrialBalance` generated from a correctly-posted `Ledger` satisfies:

```
totalDebits == totalCredits
```

This single conversion pair (`isDebitNormal` / `signedEffect` / `debitCreditPresentation`, all in `domain::NormalBalance`) is the one place the sign convention is defined; `posting`, `trialbalance`, `reporting`, and `closing` all reuse it rather than re-deriving it.

### Closing Entries and Retained Earnings

`closing::closeTemporaryAccounts(chart, ledger, retainedEarnings, cutoff)` closes all Revenue and Expense activity dated **strictly before `cutoff`** — exactly the balances `TrialBalance::generateAsOf(cutoff)` shows — into `retainedEarnings`, which must be a leaf Equity account. It posts one balanced `JournalEntryKind::Closing` entry through `posting::post`:

- each Revenue/Expense account with a non-zero balance gets one line on the opposite column of its trial-balance presentation (a credit balance is debited, a debit balance is credited), bringing it to zero;
- retained earnings gets the difference: a **credit** for net income, a **debit** for net loss (no line if revenue and expenses offset exactly).

```
Sales 700 Cr, Rent 250 Dr  ──close──►  Dr Sales 700 · Cr Rent 250 · Cr Retained Earnings 450
```

The closing entry is dated one microsecond before `cutoff` (`domain::kClosingCutoffOffset` — exactly representable on every supported platform, so the same close is persisted identically everywhere), so afterwards `generateAsOf(cutoff)` is a post-closing trial balance (temporary accounts zero, retained earnings holding the result), while anything dated at or after `cutoff` belongs to the next period.

- **Reports.** Trial balances and balance sheets include closing entries (post-closing view). Income statements exclude them (`trialbalance::ClosingEntries::Exclude`), so a closed year's income statement still reports its revenue, expenses, and net income.
- **Repeated closing.** A second close with the same cutoff finds every temporary balance already zero and throws `NothingToCloseException`; nothing is posted. If backdated activity is posted into an already-closed range, closing that cutoff again closes exactly the residual — unless the range has also been *locked* as a closed accounting period ([§7](#accounting-periods-and-period-locking)), in which case such backdated postings are rejected in the first place.
- **Guard rail.** Because income statements exclude closing entries, `posting::post` accepts a closing-kind entry only if it is exactly a complete close: Revenue/Expense/Equity accounts only, each account at most once, at most one Equity destination, and every Revenue/Expense balance brought to zero as of the entry's cutoff (its date + 1µs). Partial, reversed, split, or padded "closing" entries are rejected — whether posted live or replayed from a hand-edited snapshot — so the marker can never hide or reshape ordinary activity.

## 7. Period Semantics

`Period` is a validated, half-open range: `[start, end)`.

```
April 2026:  [2026-04-01T00:00:00Z, 2026-05-01T00:00:00Z)
```

- `start` is included; `end` is excluded.
- Adjacent periods tile a timeline without overlap or gap — one period's `end` is the next period's `start`, and that shared instant belongs to the later period only.
- Filtering is based on a `JournalEntry`'s business `date()`, never its posting order — entries are not assumed to be posted in date order.
- A whole `JournalEntry` is included or excluded as a single unit; its lines are never split across a period boundary.

This produces two distinct report shapes:

- **`TrialBalance::generateAsOf(cutoff)`** — "as of" a single instant: includes every entry whose business date is strictly before `cutoff`.
- **`TrialBalance::generateForPeriod(period)`** — "for" a period: includes every entry whose business date falls inside `[period.start(), period.end())`.

`TrialBalance::generate(...)` (the original, cumulative form) is unchanged by this: it still reflects the Ledger's full running balance, with no date filtering at all.

### Accounting Periods and Period Locking

An accounting period is a `domain::Period` — the same `[start, end)` business-date range `generateForPeriod` uses — registered on a `Ledger` with a state:

```
ledger.defineAccountingPeriod(Period(2027-01-01, 2028-01-01));   // Open
ledger.closeAccountingPeriod(Period(2027-01-01, 2028-01-01));    // Open -> Closed
```

- **Identity and shape.** A period is identified by its exact `[start, end)` bounds. Periods may not overlap (or duplicate), so no date ever belongs to two periods; adjacent periods and gaps are allowed, and periods may be defined in any order (they are kept, listed, and persisted in start order).
- **Lifecycle.** `Open → Closed`, one way. Closing an undefined period or closing twice is rejected. **Reopening is not supported**: there is no API for it, and redefining a closed range is rejected as an overlap.
- **What a closed period prevents.** `posting::post` rejects (`ClosedPeriodPostingException`) every entry — standard or closing — whose business date lies inside a closed period, before any Ledger mutation; the message names the posting date and the period. An entry dated exactly at the period's `end` belongs to the next period and is accepted. Open periods and dates outside every period are unrestricted.
- **What it does not do.** A lock is metadata about future postings only. It never changes a balance, a posted entry, a trial balance, a balance sheet, or an income statement — locking is not a reporting filter.

**Closing entries and period locking are separate operations.** *Closing entries transfer temporary-account balances* into retained earnings; *closing a period prevents subsequent postings into that period*. Neither implies the other:

- A period can be locked without a closing entry — e.g. lock months as they finish and close Revenue/Expense only at year end. The temporary balances simply stay open until a later close.
- A closing entry for cutoff `C` is dated `C − 1µs`, inside the period ending at `C`, so it must be posted **before** that period is locked. The supported year-end workflow is therefore: `close` the year, *then* lock the year's last period. Closing into an already-locked period is rejected like any other posting into it.

Snapshots persist each period's bounds and **current** state (format `v3`) — final-state semantics, not an audit log: a snapshot does not record *when* a period was closed, so it cannot tell whether a historical entry was posted before or after the close (live, only "before" is possible). Loading replays the whole journal first and then restores the periods, wherever their records appear in the file, so entries dated inside a closed period load as legitimate history, and the restored lock rejects any *new* posting dated inside it.

### Journal History Queries

`journalquery` is a read-only projection of `ledger.postedEntries()` — no second store, index, or cache:

```cpp
const auto entries = journalquery::findJournalEntries(
    ledger, JournalQuery()
                .withDateRange(Period(start, end))        // business date in [start, end)
                .withAccount(cashId)                      // on any debit or credit line
                .withKind(EntryKindFilter::StandardOnly)); // or ClosingOnly / All (default)
```

- **Filters** combine with AND; an unset filter matches everything. Entry kind comes only from `JournalEntry::kind()`, never from descriptions or line shapes.
- **Historical, not lock-aware.** A date-range query returns the same entries whether or not an accounting period covering those dates is open or closed — period locking restricts *postings*, never history.
- **Ordering.** Results are in the Ledger's posting order (ascending `PostingId`), the journal's only stable order. They are *not* re-sorted by business date: a backdated entry appears where it was posted, and entries sharing a date keep their posting order. Lines appear in their recorded order.
- **Results** are copies of the matching `PostedJournalEntry`s (posting id, business date, description, kind, currency, lines), so they stay valid after later postings. Cost is a linear scan: O(entries × lines per entry).
- **Persistence.** Queries operate on journal history only, so they return identical results before saving and after loading any v1/v2/v3 snapshot.

## 8. Formula / Computed Account Example

A computed account is a name bound to a formula string, registered with `ComputedAccountRegistry::define`:

```cpp
registry.define(ComputedAccountName("GrossProfit"), "#4000 - #5000");
```

`#4000` and `#5000` are real Chart-of-Accounts references (resolved via a caller-supplied `AccountResolver`, typically backed by a `ChartOfAccounts` + `Ledger` pair). Once defined, `GrossProfit` can be referenced from another formula with `@GrossProfit`:

```cpp
registry.define(ComputedAccountName("DoubleGrossProfit"), "@GrossProfit * 2");
```

Evaluating `DoubleGrossProfit` recursively resolves `@GrossProfit`, which resolves `#4000` and `#5000` against the real ledger — with cycle detection across the whole dependency graph, and no mutation of the underlying `Ledger` at any point.

`#code` resolves to the account's normal-balance-signed Ledger balance (so `#4000 - #5000` is revenue minus expenses), and only leaf accounts can be referenced.

Reference grammar: after `#` (account) or `@` (computed account), a reference extends over every following letter, digit, `.`, `_`, or `-`. Hyphens and dots are deliberately valid code characters (codes like `1000-01` or `1000.10` are common numbering styles), so subtraction directly after a reference must be separated from it:

| Formula | Meaning |
|---|---|
| `#1000-1` | account `1000-1` |
| `#1000 - 1` or `(#1000)-1` | account `1000` minus 1 |
| `#1000 - #2000` | account `1000` minus account `2000` |
| `#1000-#2000` | syntax error (reference `1000-` followed by `#2000`) |
| `#1000+#2000` | account `1000` plus account `2000` |

The two responsibilities are kept distinct:

```
Formula Engine   → parses and evaluates one expression string into a Money/Rational result
Computed Accounts → names formulas, resolves @name references against each other,
                     detects dependency cycles, and drives evaluation
```

The Formula Engine has no knowledge of `ComputedAccountRegistry`, `ChartOfAccounts`, or `Ledger` — it only knows `AccountResolver` and `ComputedAccountResolver`, two narrow abstractions supplied by the caller.

### Resource Limits and Complexity

The engine bounds every recursion and every super-linear cost that input can drive, so a malformed or adversarial snapshot, formula, or script is rejected with an ordinary LedgerCore error instead of overflowing the stack or hanging:

| Limit | Value | Bounds | On violation |
|---|---|---|---|
| `ChartOfAccounts::kMaxDepth` | 1000 levels | account-tree depth (checked when a child is attached, live or on load) | `ChartDepthExceededException` |
| `formula::kMaxFormulaDepth` | 128 levels | a formula's syntax-tree depth and parenthesis/unary nesting | `FormulaSyntaxException` |
| `ComputedAccountRegistry::kMaxEvaluationDepth` | 256 levels | the summed formula depth along a chain of nested `@name` references | `ComputedAccountDepthExceededException` |
| `posting::kMaxClosingEntries` | 1000 closing entries | closing entries one Ledger may hold (each one's validation replays history) | `ClosingEntryLimitExceededException` |

Tree traversals (trial balance, saving, account listings) and chart teardown are iterative. The formula limits were sized by measuring worst-case stack use, including under AddressSanitizer.

Costs worth knowing: posting, `hasPostingHistory`, and cumulative trial balances are O(1)/O(accounts) per call; as-of/period trial balances, journal queries, and closing are linear scans of history. Validating a closing entry replays history (O(history)), so a ledger with many closing entries pays O(closings × history) when posting them and again on load — about 1.2 s / 0.5 s for 1,000 closings over 100,000 entries. The closing-entry cap keeps that bounded: a snapshot can force at most 1,000 history replays, so load time stays proportional to file size instead of growing quadratically. All limits are LedgerCore errors, so the CLI reports them with exit code `2`.

These limits bound recursion depth and time, **not total memory**: input size itself is not capped, so a sufficiently large snapshot or script can still exhaust available memory. Typically that surfaces as `std::bad_alloc` (CLI exit code `3`), and posting, closing, adding accounts, and defining computed accounts are all-or-nothing under allocation failure; on a system that overcommits memory, the operating system may terminate the process instead.

## 9. Testing

**956 tests** with the server enabled (930 without it), all passing, plus 4 benchmark smoke runs when the benchmarks are built (960 in CI's GCC `Release` job; 946 on Windows): 954 GoogleTest cases (one, a `/dev/full` write-failure test, is skipped where that device does not exist, e.g. macOS; thirteen POSIX-only tests — a real `EFBIG` write failure, of the log, of a data directory (alone, in the middle of concurrent writes, and while writing a checkpoint's snapshot), of the service, and of the API, a `SIGKILL`-ed log writer, two `SIGKILL`-ed CLI tests, and the four tests of the server process — are not built on Windows), organized as one executable per module (two for the CLI) plus a single smoke test, and 2 CMake package tests.

| Module | Tests |
|---|---|
| domain (Account, ChartOfAccounts, Money, JournalEntry, NormalBalance, Period, date formatting, checked arithmetic) | 138 |
| ledger | 18 |
| posting (including idempotency keys, reversals, and recorded times) | 97 |
| formula (Lexer, Rational, Parser, Evaluator) | 118 |
| computed | 44 |
| trialbalance | 54 |
| reporting | 30 |
| closing | 52 |
| journalquery | 22 |
| persistence (snapshots, exact timestamp reconstruction, non-ASCII paths, the write-ahead log, change records, data directories, recorded times through the log and checkpoints under a stepped clock, group commit: concurrent writers, retries, fairness, requests built against changes not yet durable, a log failure mid-batch; checkpoints that fail before and after their snapshot exists; an injected sync failure, never retried) | 195 |
| exception safety (allocation-failure injection) | 7 |
| service (every change, concurrent writers/readers/checkpoints, crash-only failure) | 6 |
| cli (input parsing, command parsing, session, process-level end-to-end including `--version`, usage errors, paths with spaces, the demo script, data directories, and `SIGKILL` crash recovery) | 146 |
| server (every endpoint and error code without sockets; text round-tripping through a restart; a log failure answered 503; over real HTTP: body limits, concurrent clients racing the same keys, a graceful stop under load, an exclusive port; the real executable: exit codes, SIGTERM, the directory lock, a log failure that stops it, and `SIGKILL` under concurrent load) | 26 |
| smoke | 1 |
| package (an external `find_package` consumer: relocated install tree, and build tree) | 2 |

The suite mixes unit, integration, and property-style tests, targeted at the invariants the domain actually cares about rather than at raw line coverage:

- accounting invariants (balanced entries, unique account codes, normal-balance signs)
- Money/Rational overflow boundaries, including `INT64_MIN`
- posting atomicity (a failed post leaves the Ledger byte-for-byte unchanged)
- replay consistency (reconstructing balances from posted history matches the Ledger)
- computed-account cycle detection, including diamond dependencies that are *not* cycles
- period boundary behavior (`[start, end)` edges, adjacent-period tiling, backdated entries)
- reporting equations (Balance Sheet / Income Statement identities hold after randomized posting sequences)
- accounting periods (overlap rules, one-way lifecycle, `[start, end)` lock boundaries, atomic rejection of backdated postings, report invariance under locking, v3 final-state persistence and hand-edited period records)
- exception safety: every mutating engine operation (posting, closing, adding accounts, defining computed accounts) re-run with each of its allocations failing in turn, checking that nothing observable changed
- adversarial input: deep charts, deep formulas and dependency chains at and beyond every limit, and seeded fuzz-smoke tests that corrupt valid snapshots and feed random text to the formula and CLI parsers (no crash, only LedgerCore errors — under ASan/UBSan in CI); beyond the test suite, coverage-guided libFuzzer targets for the same three boundaries plus the write-ahead log decoder and its change records ([Fuzzing](#fuzzing))
- journal history queries (each filter and their combination, `[start, end)` boundaries, posting-order determinism, same-date ordering, exact Money/currency, read-only behaviour, identical results across save/load for v1/v2/v3)
- closing entries (sign correctness for every account type, net income/loss, contra balances, invalid targets, atomic failure, repeated and multi-year closing, report consistency before and after closing)
- persistence round trips (save → load → save is byte-identical), corruption and version handling, failed-load isolation, date-range boundaries, exact-or-rejected timestamp loading for every clock tick size (nanosecond, 100 ns, microsecond), including pre-1970 instants
- CLI behavior through the real executable (exit codes, REPL vs. script error handling, save/load)
- compile-time API guarantees (e.g. `Account` is neither copyable nor movable; the raw child-attach operation is not publicly callable)

Coverage of `src/`, measured by gcov in CI on Linux with the server built: **95.3% of lines, 99.5% of functions, 86.8% of branches** (branches taken only when an exception is thrown are left out). Most of what is not covered is the handling of system calls failing — `fstat`, `pread`, `ftruncate`, or being interrupted — which no test can cause. The exception is the write-ahead log's sync: a failed sync must never be retried, so a test-only seam in `LockedFile::sync()` fails it on demand and counts every call, and two tests (the log alone, and eight writers waiting on one group commit) prove it is never retried. Code that only runs on macOS (`F_FULLFSYNC`) or Windows counts as not built, and code that runs only in a process a test kills is not counted.

## 10. Build & Test

Requires **CMake >= 3.20** and a **C++17** compiler. Tested platforms: Linux with GCC 13 (CI also runs clang-tidy 18), macOS with AppleClang, and Windows x64 with MSVC (Visual Studio 2022, CI). Configuring with tests enabled downloads GoogleTest (v1.14.0) via CMake `FetchContent`, so the first configure needs network access; no manual GoogleTest installation is needed.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

To run the full suite under AddressSanitizer and UndefinedBehaviorSanitizer (GCC/Clang only; off by default, so normal builds are unaffected), use a separate build directory:

```sh
cmake -S . -B build-sanitize -DLEDGERCORE_SANITIZE=ON
cmake --build build-sanitize
ctest --test-dir build-sanitize --output-on-failure
```

Any UB report aborts the offending test process, so it surfaces as a CTest failure.

ThreadSanitizer cannot be combined with ASan, so it has its own option and build directory:

```sh
cmake -S . -B build-tsan -DLEDGERCORE_SANITIZE_THREAD=ON
cmake --build build-tsan
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build-tsan --output-on-failure
```

Coverage (GCC or Clang, gcov format; [gcovr](https://gcovr.com) for the report). Run the tests serially: test processes that run at once write the same `.gcda` files, and libgcov can corrupt them.

```sh
cmake -S . -B build-coverage -DCMAKE_BUILD_TYPE=Debug -DLEDGERCORE_COVERAGE=ON -DLEDGERCORE_BUILD_SERVER=ON
cmake --build build-coverage
ctest --test-dir build-coverage
gcovr --root . --filter 'src/' --exclude-unreachable-branches --exclude-throw-branches build-coverage
```

On Windows, Visual Studio generators build several configurations in one build directory, so the configuration is chosen when building and testing (PowerShell or `cmd`):

```sh
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

`LEDGERCORE_SANITIZE`, `LEDGERCORE_SANITIZE_THREAD`, and `LEDGERCORE_COVERAGE` are GCC/Clang-only; sanitizer, coverage, and clang-tidy runs are part of the Linux CI.

Build options:

| Option | Default | Effect |
|---|---|---|
| `LEDGERCORE_BUILD_TESTS` | `ON` when LedgerCore is the top-level project, `OFF` when included by another project | builds the test suite (and fetches GoogleTest) |
| `LEDGERCORE_SANITIZE` | `OFF` | builds everything with ASan + UBSan |
| `LEDGERCORE_SANITIZE_THREAD` | `OFF` | builds everything with ThreadSanitizer (not combinable with `LEDGERCORE_SANITIZE`) |
| `LEDGERCORE_COVERAGE` | `OFF` | builds everything with gcov instrumentation, at `-O0` (not combinable with a sanitizer) |
| `LEDGERCORE_WARNINGS_AS_ERRORS` | `OFF` | makes any compiler warning in LedgerCore's own targets an error (`-Werror` / `/WX`); CI turns it on. Off by default so a newer compiler's new warnings never break a source build |
| `LEDGERCORE_BUILD_SERVER` | `OFF` | builds `ledgercore-server` and its tests; fetches cpp-httplib and nlohmann/json (header-only, pinned by SHA-256). Off by default so the engine and CLI build with no third-party code; CI turns it on |
| `LEDGERCORE_BUILD_BENCHMARKS` | `OFF` | builds `ledgercore-engine-benchmarks` (Google Benchmark, pinned by SHA-256) and `ledgercore-loadgen`, and registers a short smoke run of each with CTest; see [`docs/benchmarks.md`](docs/benchmarks.md). CI turns it on in the GCC `Release` and Windows jobs |
| `LEDGERCORE_INSTALL` | `ON` when LedgerCore is the top-level project, `OFF` when included by another project | installs the engine library as the `LedgerCore` CMake package |

### Using LedgerCore as a Library

The engine is one CMake target, **`LedgerCore::ledgercore`**: all ten module libraries, their public headers (`#include "ledgercore/<module>/<Header>.h"`), and the C++17 requirement. It has no external dependencies, and it contains no CLI code — the `ledgercore` executable is a separate target that library users never link. The installable package is available from version 1.1.0.

**Installed package.** `cmake --install` places the headers, the static libraries, and a relocatable CMake package under the prefix (plus the `ledgercore` executable in `bin/`):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix /opt/ledgercore
```

```
/opt/ledgercore/
├── bin/ledgercore
├── include/ledgercore/<module>/*.h
└── lib/
    ├── libledgercore_<module>.a                 (10 module libraries)
    └── cmake/LedgerCore/                        LedgerCoreConfig.cmake, LedgerCoreConfigVersion.cmake,
                                                 LedgerCoreTargets.cmake, LedgerCoreTargets-<config>.cmake
```

```cmake
find_package(LedgerCore 1.1 CONFIG REQUIRED)    # e.g. with -DCMAKE_PREFIX_PATH=/opt/ledgercore
target_link_libraries(my_app PRIVATE LedgerCore::ledgercore)
```

```cpp
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/trialbalance/TrialBalance.h"
```

The package version comes from `project()`, with same-major-version compatibility: version 1.1.0 satisfies a request for `1.0` or `1.1`, but not `1.2` or `2.0`. The installed tree contains no absolute paths, so it can be copied or moved; [`tests/package/`](tests/package) verifies this by installing, moving the tree, then building and running an external consumer against it. A LedgerCore build directory can also be used without installing, via `-DLedgerCore_DIR=<build-dir>`.

**In-tree.** `add_subdirectory()` or `FetchContent` provides the same `LedgerCore::ledgercore` target (and the individual `ledgercore_<module>` targets) without installing anything; tests, the GoogleTest download, and install rules are off by default in this mode:

```cmake
add_subdirectory(LedgerCore)
target_link_libraries(my_app PRIVATE LedgerCore::ledgercore)
```

The libraries are static. Building them into a shared library needs position-independent code (`-DCMAKE_POSITION_INDEPENDENT_CODE=ON` when building LedgerCore).

Debug libraries carry a `d` suffix (`ledgercore_domaind.lib`, `libledgercore_domaind.a`), so a Debug and a Release build can be installed into the same prefix, and `find_package` picks the one matching the consumer's configuration. With MSVC, a consumer must use the same configuration (Debug or Release) and the same runtime library as the LedgerCore build it links: MSVC refuses to link mixed `_ITERATOR_DEBUG_LEVEL` or `RuntimeLibrary` values (error LNK2038). LedgerCore uses CMake's default runtime — the DLL runtime, `/MD` (Release) and `/MDd` (Debug); a project using the static runtime (`/MT`) builds LedgerCore with the same `CMAKE_MSVC_RUNTIME_LIBRARY`.

Journal entry dates are supported from 1900-01-01 up to (not including) 2200-01-01 UTC — the range the snapshot format's nanosecond timestamps can represent with margin. The CLI and persistence reject dates outside it rather than clamping them.

### Continuous Integration

GitHub Actions ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) runs on every push to `main` and every pull request, on `ubuntu-24.04` and `windows-2022`. Any configure, build, or test failure, sanitizer report, or clang-tidy finding fails the run. The GCC, sanitizer, and MSVC builds use `-DLEDGERCORE_WARNINGS_AS_ERRORS=ON`, so any compiler warning in project code fails them as well; the warning count is still written to the job summary. Every job but fuzzing builds the server too (`-DLEDGERCORE_BUILD_SERVER=ON`).

| Job | Toolchain / configuration | Checks |
|---|---|---|
| Build and test | GCC, `Release`, warnings as errors, benchmarks built and smoke-run | configure, build, full CTest suite, `strace` checks that each save syncs the file, renames, then syncs the directory, that each write-ahead log append is synced before the next, and that each data directory change is synced before it returns, source tree left clean |
| ASan + UBSan | GCC, `Debug`, `-DLEDGERCORE_SANITIZE=ON`, warnings as errors | confirms both sanitizers are compiled in and linked, then the full CTest suite (with LeakSanitizer) |
| TSan | GCC, `Debug`, `-DLEDGERCORE_SANITIZE_THREAD=ON`, warnings as errors | confirms ThreadSanitizer is compiled in and linked, then the full CTest suite; any data race fails the test that hits it |
| Coverage | GCC, `Debug`, `-DLEDGERCORE_COVERAGE=ON`, warnings as errors | the full CTest suite (serially), then a gcovr report of `src/`: the summary and per-file table on the run page, the HTML report as an artifact; fails below 94% of lines, 99% of functions, or 85% of branches (exception-only branches excluded) |
| Static analysis | clang-tidy 18 with [`.clang-tidy`](.clang-tidy) | every `src/**/*.cpp` file and project headers; any finding is an error |
| Windows | MSVC (Visual Studio 2022, `windows-2022`), `Release` and `Debug`, warnings as errors, benchmarks built and smoke-run | configure, build, full CTest suite in both configurations, both configurations installed into one prefix and consumed by an external `find_package` project, source tree left clean |
| Fuzzing | Clang 18 + libFuzzer, ASan + UBSan, `-DLEDGERCORE_BUILD_FUZZERS=ON` | replays every seed corpus, then fuzzes each target for 60 s; any crash, sanitizer report, hang, or contract violation fails the job and uploads the failing input |

To reproduce locally, use the build and sanitizer commands above (add `-DCMAKE_BUILD_TYPE=Release` or `Debug` to match CI), and for static analysis:

```sh
cmake -S . -B build-tidy -DCMAKE_CXX_COMPILER=clang++ -DLEDGERCORE_BUILD_SERVER=ON
find src -name '*.cpp' | xargs clang-tidy -p build-tidy --quiet
```

### Fuzzing

Five coverage-guided [libFuzzer](https://llvm.org/docs/LibFuzzer.html) targets in [`fuzz/`](fuzz) cover the inputs LedgerCore accepts from outside:

| Target | Input | Checked for every input |
|---|---|---|
| `ledgercore_snapshot_fuzzer` | bytes read as a snapshot, in memory | a documented exception or a session; same outcome twice; an accepted snapshot saves, reloads, and saves again byte-identically |
| `ledgercore_formula_fuzzer` | a formula, parsed and evaluated against fixed books, directly and as a computed account | a value or a LedgerCore exception; same outcome twice |
| `ledgercore_cli_fuzzer` | a script run through the CLI's command layer on a fresh session (`save`/`load` lines skipped, no shell, no files) | every failure handled by the command layer (never the CLI's "internal error"); identical transcript twice |
| `ledgercore_wal_fuzzer` | bytes decoded as a write-ahead log, in memory | `WalCorruptionException` or decoded records; same outcome twice; the accepted records re-encode to exactly the valid prefix, which decodes to the same records |
| `ledgercore_change_fuzzer` | NUL-separated write-ahead log change records, applied in order to a fresh session | a documented exception or the change; a rejected record changes nothing; replaying only the accepted records reaches the same state; that state's snapshot reloads to the same state |

Fuzzing is opt-in and needs Clang with the libFuzzer runtime (on Ubuntu: `clang` and `libclang-rt-<version>-dev`; Apple's Clang does not ship it). `LEDGERCORE_BUILD_FUZZERS=ON` instruments the whole build directory with libFuzzer coverage plus ASan and UBSan, so use a separate build directory; normal builds are unaffected, and the fuzz targets are never installed or packaged:

```sh
cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DLEDGERCORE_BUILD_FUZZERS=ON -DLEDGERCORE_BUILD_TESTS=OFF
cmake --build build-fuzz
ctest --test-dir build-fuzz                           # replays every seed once

mkdir -p fuzz-work && cp fuzz/corpus/snapshot/* fuzz-work/
build-fuzz/fuzz/ledgercore_snapshot_fuzzer -max_total_time=300 -timeout=5 \
    -dict=fuzz/dictionaries/snapshot.dict fuzz-work   # likewise: formula, cli, wal, change
```

Seed corpora live in `fuzz/corpus/<target>/` and token dictionaries in `fuzz/dictionaries/<target>.dict`; fuzz in a scratch directory so the committed seeds stay small. A failing input is written to `crash-<hash>` (or `timeout-`, `oom-`); replay it with `build-fuzz/fuzz/ledgercore_<target>_fuzzer crash-<hash>`, fix the defect, and add a minimized copy (`-minimize_crash=1`) to the target's seed corpus so CTest replays it from then on.

### Running the Server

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

### Running the CLI

The executable is built at `build/src/cli/ledgercore` (with Visual Studio generators, `build\src\cli\<config>\ledgercore.exe`). A new session uses USD; a loaded snapshot keeps the currency it was saved with.

```sh
build/src/cli/ledgercore                    # interactive REPL, in memory
build/src/cli/ledgercore --script session.txt
build/src/cli/ledgercore --data-dir books   # REPL; every change saved to books/ as it is made
build/src/cli/ledgercore --data-dir books --script session.txt
build/src/cli/ledgercore --version          # prints the version, e.g. 1.1.0, and exits 0
```

`--version` prints only the version number — the CMake `project()` version, the same one the installed package reports — and exits without starting a session. Any other argument combination prints `usage: ledgercore [--data-dir <dir>] [--script <path>] | --version` and exits with code `1`.

With `--data-dir`, a missing or empty directory is created as a new ledger (in USD); a directory holding anything else is refused and left untouched, as is one another `ledgercore` process has open. A session in a data directory looks like this — killing the process at any point loses nothing it reported as done:

```
$ ledgercore --data-dir books
LedgerCore CLI -- data directory books; every change is saved as it is made.
Recovered change 41 (6 replayed from the log after the snapshot of change 35).
ledgercore> post --date 2026-03-01 --description Sale --debit 1000:12.50 --credit 4000:12.50
posted entry #39
ledgercore> checkpoint
checkpoint: snapshot of change 42 written, log restarted
```

A client that may retry gives each post an idempotency key; corrections are reversals, never edits:

```
ledgercore> post --date 2026-03-02 --description "Order 1001" --debit 1000:80.00 --credit 4000:80.00 --key order-1001
posted entry #40
ledgercore> post --date 2026-03-02 --description "Order 1001" --debit 1000:80.00 --credit 4000:80.00 --key order-1001
entry #40 was already posted with key 'order-1001'; nothing changed
ledgercore> reverse 40 --date 2026-03-05 --description "Order 1001 cancelled" --key cancel-1001
posted entry #41, reversing entry #40
ledgercore> journal --from 2026-03-02 --to 2026-03-06
Journal (USD): 2 entries
#40  2026-03-02  standard  "Order 1001"  key order-1001  reversed by #41
  DEBIT   1000      Cash                             80.00 USD
  CREDIT  4000      Sales                            80.00 USD
#41  2026-03-05  standard  "Order 1001 cancelled"  key cancel-1001  reverses #40
  CREDIT  1000      Cash                             80.00 USD
  DEBIT   4000      Sales                            80.00 USD
```

Example script:

```
account create-root --code 1000 --name Cash --type asset
account create-root --code 4000 --name Sales --type revenue
post --date 2026-04-15 --description "Sold widgets" --debit 1000:250.00 --credit 4000:250.00
trial-balance
balance-sheet --as-of 2026-05-01
income-statement --from 2026-04-01 --to 2026-05-01
computed define --name GrossProfit --formula "#4000"
save books.snapshot
```

Closing a year into retained earnings (account `3100`, an Equity account) — all Revenue/Expense activity before 2027-01-01 — and then locking that year against further postings (`--end` is exclusive):

```
period create --start 2026-01-01 --end 2027-01-01
close --retained-earnings 3100 --as-of 2027-01-01
period close --start 2026-01-01 --end 2027-01-01
period list
```

Querying journal history (`--from`/`--to` together, `--to` exclusive; `--standard` and `--closing` are mutually exclusive; filters combine):

```
journal
journal --from 2026-01-01 --to 2027-01-01
journal --account 4000 --standard
journal --closing
```

```
Journal (USD): 1 entry
#3  2026-12-31T23:59:59.999999000Z  closing  "Closing entry"
  DEBIT   4000      Sales                           700.00 USD
  CREDIT  5000      Rent                            250.00 USD
  CREDIT  3100      RetainedEarnings                450.00 USD
```

In the REPL, a failing command prints `error: ...` and the session continues. In `--script` mode the first failing command stops the run with exit code `1` (command syntax, a malformed date or amount, a date outside the supported range, or a snapshot file problem) or `2` (a rule enforced by the engine, e.g. an unbalanced entry, an unknown account, or posting to a group account); `3` means an unexpected internal error. A script that completes exits `0`.

## 11. Demo Walkthrough

[`examples/demo.txt`](examples/demo.txt) is a 27-command script that exercises the whole system: a chart with a group account, a fiscal year, three postings, a trial balance and income statement, two computed accounts (one referencing the other), a journal query, a year-end close into retained earnings, a period lock, a post-closing balance sheet, and a save → load → save round trip. A CTest case runs it on every build, so it stays in sync with the CLI.

```sh
cmake -S . -B build && cmake --build build
cd build                       # the demo writes its two snapshots here (ignored by git)
src/cli/ledgercore --script ../examples/demo.txt
cmp demo.snapshot demo-reloaded.snapshot && echo "reloaded session saves identically"
```

What to look for in the output:

- **Income statement:** Sales 700.00, Rent 250.00, Net Income 450.00.
- **Computed accounts:** `EstimatedTax` = `@NetIncome * 0.3` = `135.00 USD`, evaluated with exact rational arithmetic.
- **Closing:** `posted closing entry #4 into 3100 as of 2027-01-01 (net income 450.00 USD)`; `journal --closing` shows it dated `2026-12-31T23:59:59.999999000Z` (one microsecond before the cutoff), with Sales and Rent brought to zero.
- **Balance sheet:** Assets 700.00 = Liabilities 250.00 + Retained Earnings 450.00, unclosed net income 0.00.
- **Reload:** the trial balance after `load` matches the one before `save`, and `cmp` finds the two snapshots byte-identical. The snapshot itself (`demo.snapshot`) is plain text and worth reading: chart, `ENTRY`/`CLOSING` records in exact minor units, the `PERIOD` lock, and the computed definitions.

To see the period lock reject a backdated posting while later dates are still accepted, continue interactively from the saved snapshot:

```sh
printf '%s\n' 'load demo.snapshot' \
  'post --date 2026-12-15 --description "Late sale" --debit 1010:10.00 --credit 4000:10.00' \
  'post --date 2027-01-05 --description "New year sale" --debit 1010:10.00 --credit 4000:10.00' \
  | src/cli/ledgercore
# output includes:
# error: Cannot post an entry dated 2026-12-15 into closed accounting period [2026-01-01, 2027-01-01)
# posted entry #5
```

## 12. Project Structure

```
LedgerCore/
├── .github/workflows/
│   └── ci.yml
├── cmake/
│   ├── CompilerWarnings.cmake
│   ├── LedgerCoreConfig.cmake.in
│   ├── LedgerCorePackage.cmake
│   └── Sanitizers.cmake
├── examples/
│   └── demo.txt
├── bench/                (opt-in benchmarks: Google Benchmark engine costs, ledgercore-loadgen)
├── docs/
│   ├── benchmarks.md     (method, environment, baseline and group-commit results)
│   └── design.md         (design decisions, alternatives rejected, failure model)
├── fuzz/                 (opt-in libFuzzer targets, seed corpora, dictionaries)
├── src/
│   ├── domain/
│   ├── ledger/
│   ├── posting/
│   ├── trialbalance/
│   ├── formula/
│   ├── computed/
│   ├── reporting/
│   ├── closing/
│   ├── journalquery/
│   ├── persistence/
│   ├── service/
│   ├── textinput/
│   ├── server/           (optional: LEDGERCORE_BUILD_SERVER)
│   └── cli/
├── tests/
│   ├── domain/
│   ├── ledger/
│   ├── posting/
│   ├── trialbalance/
│   ├── formula/
│   ├── computed/
│   ├── reporting/
│   ├── closing/
│   ├── journalquery/
│   ├── persistence/
│   ├── service/
│   ├── server/
│   ├── exceptionsafety/
│   ├── cli/
│   ├── package/
│   ├── support/
│   └── smoke_test.cpp
├── .clang-tidy
├── CMakeLists.txt
├── LICENSE
└── README.md
```

Each library `src/<module>/` directory contains its own `CMakeLists.txt`, `include/ledgercore/<module>/` (public headers), and `src/` (implementation); each `tests/<module>/` directory mirrors it with its own GoogleTest executable. `src/cli/` has no public headers: its command layer is an internal, uninstalled static library (`ledgercore_cli_logic`) shared by the `ledgercore` executable, the CLI tests, and the fuzz targets.

## 13. Design Principles

- **Domain-first architecture** — every dependency arrow points toward `domain`; nothing in `domain` knows any other module exists.
- **Explicit invariants, enforced structurally where possible** — e.g. the Chart of Accounts tree cannot contain a cycle because the API to construct one doesn't exist, not because a runtime check rejects it.
- **Immutable value/domain objects** — `Money`, `Currency`, `JournalEntry`, `Account`, `Period`, and generated snapshots (`TrialBalance`, `BalanceSheet`, `IncomeStatement`) have no setters and no path to a partially-valid state.
- **Validate-then-commit** — posting (`posting::prepare`, then `posting::commit`) and `ChartOfAccounts` mutation both run every fallible check before touching any persistent state, so a rejected operation leaves nothing changed.
- **Exact monetary arithmetic** — `Money` and `Rational` are backed by `std::int64_t` with overflow checked before every operation; there is no floating point anywhere in an accounting calculation.
- **Single source of truth for normal-balance rules** — `domain::isDebitNormal` / `signedEffect` / `debitCreditPresentation` are defined once and reused by `posting`, `trialbalance`, `reporting`, and `closing`.
- **Deterministic output** — the same inputs always produce the same `TrialBalance`, `BalanceSheet`, `IncomeStatement`, or formula evaluation result.
- **No report caching** — Trial Balance and report snapshots are regenerated on demand from the `Ledger`; there is no cache to keep coherent. Persistence stores only the chart, the journal history, accounting periods, and computed definitions, and rebuilds balances by replaying history.
- **Tests mapped to accounting invariants** — test names and property tests target specific accounting properties (balance, atomicity, replay consistency, cycle-freedom), not just code paths.

## 14. Known Limitations

- **One currency per ledger.** Cross-currency arithmetic is rejected, and there is no currency conversion.
- **Final-state persistence, not a full audit log.** Snapshots record when each posting was recorded, but each accounting period only in its current state, not when it was locked.
- **Accounting periods cannot be reopened** (`Open → Closed` is one-way).
- **The ledger is held twice in memory** while a data directory is open: a working copy that changes are checked against before they are durable, and the durable copy readers see (see [Group commit](docs/benchmarks.md#group-commit)).
- **One process per data directory.** A data directory is locked while open, so only one process can use it at a time (many clients can share it through that process, e.g. `ledgercore-server`); there is no replication or log shipping. The log is compacted only by an explicit `checkpoint`.
- **At most 1,000 closing entries per ledger.** Closing validation replays history, and the cap bounds that cost; it is a limit, not an incremental algorithm.
- **Memory is not bounded.** The resource limits bound recursion and time, not input size (see [Resource Limits](#resource-limits-and-complexity)).
- **Static libraries only, no prebuilt binaries.** LedgerCore is built from source with CMake; there is no shared-library build option and no package-manager (vcpkg/Conan) recipe.
- **Platforms.** Linux (GCC), macOS (AppleClang), and Windows x64 (MSVC) are tested; sanitizer and clang-tidy runs are Linux-only. MinGW-w64 is not part of CI. The CLI takes file paths as narrow command-line arguments, so on Windows a path the process's narrow encoding cannot represent cannot be passed to it (the library API takes `std::filesystem::path` and has no such limit).
- **System-call failures are tested only where a test can cause them**: a full disk or a file-size limit for real, and a failed sync of the write-ahead log by injection. Failures of `pread`, `ftruncate`, and the snapshot's and directory's syncs are not injected, so their handling is reviewed rather than tested (see [Testing](#9-testing)).

## 15. Current Status

Latest release: version **1.1.0**, tagged `v1.1.0` (adds the installable CMake package; engine behaviour is identical to `v1.0.0`/`v1.0.1`). `main` has unreleased changes since that tag: the HTTP/JSON server (`ledgercore-server`), snapshot formats `v4` and `v5` (not yet declared stable), and the deprecation of `PostedJournalEntry::postedAt()`. Implemented: Chart of Accounts, Account hierarchy with AccountType inheritance, Money, Currency safety, exact integer-based monetary arithmetic, Journal Entries, Ledger, Posting Engine, cumulative/as-of/period-aware Trial Balance, the Formula Engine, Computed Accounts, Balance Sheet, Income Statement, closing entries into retained earnings, accounting periods with period locking, journal history queries, idempotent posting requests and reversal entries, snapshot persistence, crash-safe data directories (write-ahead log plus checkpoints), the `ledgercore` CLI, and the `ledgercore-server` HTTP/JSON service.

- 956 tests (with the server), all passing: GCC (CI) and AppleClang, in the normal, the AddressSanitizer/UndefinedBehaviorSanitizer, and the ThreadSanitizer builds, and MSVC (CI), in `Release` and `Debug`
- Clean build, zero project compiler warnings (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion` and related flags, applied to every project target)
- Production dependency graph verified directly against CMake target links and `#include` usage — no undocumented dependency exists

This is not a claim of production readiness — see [Overview](#1-overview).

## 16. Roadmap

Reasonable, currently-unimplemented future work:

- Reopening a closed accounting period (deliberately unsupported today: `Open → Closed` is one-way)
- Incremental closing-entry validation, which would remove the need for the closing-entry cap
- Richer fiscal-period abstractions (e.g. named fiscal calendars) built on top of the existing `Period` primitive
- Additional reporting capabilities (e.g. comparative periods, cash flow statement)
- Performance work on full-history replay in `generateAsOf`/`generateForPeriod`, if a future use case demonstrates it's actually needed

None of the above is implemented today.

## 17. License

LedgerCore is released under the MIT License. See [`LICENSE`](LICENSE) for the full text.

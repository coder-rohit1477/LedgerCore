# Features

Everything LedgerCore does, by area, and the engineering behind it. For how to run it, see the [README](../README.md#quick-start).

## Engineering highlights

Each item below is backed by the test suite or CI in this repository unless marked as a measurement.

- **Exact money.** `Money` is `std::int64_t` minor units, never floating point; every arithmetic operation is overflow-checked before it executes, including `INT64_MIN` negation. Formulas use exact `Rational` arithmetic.
- **Double-entry invariants.** A `JournalEntry` cannot be constructed unbalanced; posting is the only way to change a `Ledger`, and `posting::prepare` validates everything before `posting::commit` mutates anything; every generated Trial Balance verifies `totalDebits == totalCredits`; the Balance Sheet identity is checked across randomized posting sequences.
- **Determinism.** Reports are ordered by account code, never by hash-map order; save → load → save is byte-identical (tested, and checked again by the demo); a closing entry's timestamp is persisted identically on every platform.
- **Exception safety.** Posting, closing, adding accounts, and defining computed accounts are all-or-nothing. A dedicated test binary replaces the global allocator and re-runs each operation with every one of its allocations failing in turn, checking that no observable state changed.
- **Persistence through the front door.** Loading a snapshot rebuilds the session by replaying every journal entry through `posting::post`, so a hand-edited file is held to exactly the rules live callers are; a failed load never yields a partial session.
- **Crash-safe data directories.** With `--data-dir`, every change is checked, appended to a write-ahead log and synced to stable storage, and only then made visible — so a change is reported only once it would survive a crash or power loss, and a rejected change is never logged. Each log record has separate header and payload CRC32C checksums, so a torn final record (a change never reported as made) is told apart from corruption; checkpoints swap in a new snapshot and an empty log, and are safe to interrupt at every step. An end-to-end test drives the real CLI and `SIGKILL`s it 25 times, mid-command and mid-checkpoint, checking that every acknowledged change survives; `strace` in CI checks that every append is synced, and that a change is synced before it returns.
- **Exactly-once postings: idempotency keys and reversals.** A posting request may carry an idempotency key: retrying it — after a timeout, a lost reply, or a crash — returns the original entry instead of posting twice, and the same key with a *different* request is refused rather than silently answered. A retry is answered without being logged, since it changes nothing. A second crash test retries every post whose reply a `SIGKILL` cut off — deliberately covering a request lost before it arrived, a reply lost after the post was logged, and kills at random points — and requires *every* entry sent to be in the journal exactly once. Posted entries are never edited: a correction is a reversal, the exact mirror of the original, linked to it, reversible at most once, and — like every other rule — re-checked when a snapshot or log is replayed.
- **Durable transaction time.** Every posting records when the ledger recorded it, besides its business date: the question an audit asks of a backdated entry. The time is read once, before the change is logged, and logged with it, so a crash and replay reproduce it exactly; it never goes backwards (an NTP step back still yields strictly increasing times, and the engine refuses an earlier one even from a hand-edited file); and it is truncated to microseconds, which every platform's clock represents exactly, so a directory written on Linux loads on macOS. Entries saved before this have an unknown time, never an invented one.
- **Group commit.** Concurrent changes take turns in arrival order (a ledger needs one order of postings) and share syncs: while one sync runs, the changes that arrive queue up, and the next sync makes them all durable at once — 8,035 durable postings per second at 64 clients against 250 before, with a flat 8 ms median, on the [measured machine](benchmarks.md). Each change is checked against every change before it, durable or not, using a private working copy of the ledger; readers see a second copy that the leader of each sync brings up to date by replaying the newly durable records with the same code a restart uses to recover, so what is served is what a crash would recover. Measuring the first version found that on APFS a write to a file waits for an `F_FULLFSYNC` of it in progress, which is why only the leader writes to the log (one write per batch).
- **A concurrent HTTP/JSON service.** `ledgercore-server` serves the ledger to many clients at once, sharing syncs between them (above); reads run in parallel and never wait for a sync, because the exclusive lock covers only the in-memory step after changes are durable. Postings require an `Idempotency-Key`, so every client retry is safe; amounts are exact decimal strings, and unknown fields, unknown query parameters, and JSON numbers for money are rejected rather than ignored. Everything is bounded (worker threads, queued connections, body size, timeouts), it binds to loopback by default, and a failed log write takes it out of service (503) until a restart recovers. ThreadSanitizer runs the whole suite in CI, including clients racing to post the same keys over real sockets; removing any one lock makes it fail. An end-to-end test `SIGKILL`s the real server four times while clients post and retry, restarting it on the same port: every key ends up posted exactly once, as the entry its client was told about — including the requests whose entry was durable but whose reply the kill cut off, which the retry gets back as a replay (and which, without keys, become duplicates: that mutation fails the test).
- **Bounded adversarial input.** Explicit limits on chart depth, formula depth, computed-evaluation depth, and closing-entry count (see [Resource Limits](accounting.md#resource-limits-and-complexity)) turn hostile snapshots and formulas into ordinary errors instead of unbounded recursion or quadratic hangs.
- **Verification.** 960 tests, including two that build and run an external project against the installed (and relocated) CMake package. CI on every push: GCC 13 `Release`, plus `strace` checks that every save syncs the file, renames it, then syncs the directory, that every write-ahead log append is synced before the next, and that each data directory change made by one caller at a time is written and synced before it returns; GCC `Debug` with AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer; GCC `Debug` with ThreadSanitizer; line and branch coverage of `src/` with gcov (95% of lines, 99% of functions, 87% of branches, with a floor that fails CI); clang-tidy 18 with any finding fatal; MSVC (Visual Studio 2022) on Windows, `Release` and `Debug`. The same suite is also run locally on macOS with AppleClang, in `Release` and under ASan/UBSan. Project targets build with zero warnings under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion`.

**Benchmarks** ([`bench/`](../bench/), results and method in [`docs/benchmarks.md`](benchmarks.md)) are reproducible: Google Benchmark for the engine's in-memory costs, and a closed-loop load generator for durable throughput and latency with 1–64 concurrent clients. The baseline, on an Apple M5 with `F_FULLFSYNC`:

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

## Features by area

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
- Documented reference grammar: `-` and `.` are valid account-code characters, so `#1000-1` names account `1000-1`; subtraction after a reference needs whitespace (`#1000 - 1`) — see [§8](accounting.md#formulas-and-computed-accounts)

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
- `closing::closeTemporaryAccounts` closes every Revenue and Expense balance into a designated Equity (retained-earnings) account through one balanced closing journal entry, posted through `posting::post` — see [§6](accounting.md#closing-entries-and-retained-earnings)
- Invalid targets (non-Equity, group, unknown) and empty closes are rejected before the Ledger is touched
- Repeated closing is decided by the journal itself — no hidden "closed" flag

### Accounting Periods & Period Locking
- Accounting periods are `[start, end)` business-date ranges owned by the `Ledger`, with a one-way `Open → Closed` lifecycle
- `posting::post` rejects any entry — standard or closing — whose business date falls inside a closed period, before touching the Ledger
- Overlapping or duplicate periods are rejected; adjacent periods and gaps are allowed
- Locking never changes a balance, a posted entry, or any report — see [§7](accounting.md#accounting-periods-and-period-locking)

### Journal History Queries
- `journalquery::findJournalEntries(ledger, query)` returns posted journal entries matching an immutable `JournalQuery`: business-date range (`[start, end)`), account involvement (any debit or credit line), and kind (all / standard only / closing only), combined with AND
- Results keep the Ledger's posting order and are lifetime-safe copies; querying is read-only — see [§7](accounting.md#journal-history-queries)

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
- `ledgercore-server --data-dir <dir>` serves a data directory over HTTP (built with `-DLEDGERCORE_BUILD_SERVER=ON`); see [Running the Server](http-api.md#running-the-server) for the API
- Accounts, postings (`Idempotency-Key` required; a retry is answered `200` with `Idempotent-Replayed: true`), reversals, a paginated journal, and trial balances, with `/healthz` and `/readyz` for supervisors
- Concurrent: any number of reads in parallel with changes, which take turns in arrival order and share syncs (group commit); durable before acknowledged, exactly as the CLI's data directories
- SIGINT/SIGTERM stop it gracefully (requests in flight complete, then a checkpoint); a write-ahead log failure stops it with exit code 1, for a supervisor to restart it

### Period Accounting
- Validated, half-open `Period` type: `[start, end)`
- As-of reporting (single cutoff) and period-activity reporting (start/end range)
- Business-date-based `JournalEntry` filtering — never posting order
- A whole `JournalEntry` is included or excluded as one unit; its lines are never split across a boundary

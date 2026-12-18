# Architecture

How the code is organized, and why. The reasons behind the persistence, concurrency, and API design are in [design.md](design.md).

## Layers

The reasons behind the persistence, concurrency, and API design — with the alternatives rejected and the failure model — are in [`docs/design.md`](design.md).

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
- **Resource limits sit at the input boundaries** — chart construction, formula parsing, computed evaluation, and closing-entry posting — the places a snapshot or formula can drive unbounded recursion or work (see [Resource Limits](accounting.md#resource-limits-and-complexity)).

`closing` is its own module because it needs both `posting` (to post the closing entry) and `trialbalance` (to read as-of balances), and `posting` must not depend on `trialbalance`.

`persistence` reconstructs a session only through the engine's public APIs (chart construction, `posting::addChildAccount`, `JournalEntry::create`, `posting::post`, `ComputedAccountRegistry::define`). `cli` owns one session (chart, ledger, computed registry) and translates text commands into those same APIs.

## Modules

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

## Project structure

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
├── CHANGELOG.md          (what changed in each release)
├── CMakeLists.txt
├── LICENSE
└── README.md
```

Each library `src/<module>/` directory contains its own `CMakeLists.txt`, `include/ledgercore/<module>/` (public headers), and `src/` (implementation); each `tests/<module>/` directory mirrors it with its own GoogleTest executable. `src/cli/` has no public headers: its command layer is an internal, uninstalled static library (`ledgercore_cli_logic`) shared by the `ledgercore` executable, the CLI tests, and the fuzz targets.

## Design principles

- **Domain-first architecture** — every dependency arrow points toward `domain`; nothing in `domain` knows any other module exists.
- **Explicit invariants, enforced structurally where possible** — e.g. the Chart of Accounts tree cannot contain a cycle because the API to construct one doesn't exist, not because a runtime check rejects it.
- **Immutable value/domain objects** — `Money`, `Currency`, `JournalEntry`, `Account`, `Period`, and generated snapshots (`TrialBalance`, `BalanceSheet`, `IncomeStatement`) have no setters and no path to a partially-valid state.
- **Validate-then-commit** — posting (`posting::prepare`, then `posting::commit`) and `ChartOfAccounts` mutation both run every fallible check before touching any persistent state, so a rejected operation leaves nothing changed.
- **Exact monetary arithmetic** — `Money` and `Rational` are backed by `std::int64_t` with overflow checked before every operation; there is no floating point anywhere in an accounting calculation.
- **Single source of truth for normal-balance rules** — `domain::isDebitNormal` / `signedEffect` / `debitCreditPresentation` are defined once and reused by `posting`, `trialbalance`, `reporting`, and `closing`.
- **Deterministic output** — the same inputs always produce the same `TrialBalance`, `BalanceSheet`, `IncomeStatement`, or formula evaluation result.
- **No report caching** — Trial Balance and report snapshots are regenerated on demand from the `Ledger`; there is no cache to keep coherent. Persistence stores only the chart, the journal history, accounting periods, and computed definitions, and rebuilds balances by replaying history.
- **Tests mapped to accounting invariants** — test names and property tests target specific accounting properties (balance, atomicity, replay consistency, cycle-freedom), not just code paths.

## Known limitations

- **One currency per ledger.** Cross-currency arithmetic is rejected, and there is no currency conversion.
- **Final-state persistence, not a full audit log.** Snapshots record when each posting was recorded, but each accounting period only in its current state, not when it was locked.
- **Accounting periods cannot be reopened** (`Open → Closed` is one-way).
- **The ledger is held twice in memory** while a data directory is open: a working copy that changes are checked against before they are durable, and the durable copy readers see (see [Group commit](benchmarks.md#group-commit)).
- **One process per data directory.** A data directory is locked while open, so only one process can use it at a time (many clients can share it through that process, e.g. `ledgercore-server`); there is no replication or log shipping. The log is compacted only by an explicit `checkpoint`.
- **At most 1,000 closing entries per ledger.** Closing validation replays history, and the cap bounds that cost; it is a limit, not an incremental algorithm.
- **Memory is not bounded.** The resource limits bound recursion and time, not input size (see [Resource Limits](accounting.md#resource-limits-and-complexity)).
- **Static libraries only, no prebuilt binaries.** LedgerCore is built from source with CMake; there is no shared-library build option and no package-manager (vcpkg/Conan) recipe.
- **Platforms.** Linux (GCC), macOS (AppleClang), and Windows x64 (MSVC) are tested; sanitizer and clang-tidy runs are Linux-only. MinGW-w64 is not part of CI. The CLI takes file paths as narrow command-line arguments, so on Windows a path the process's narrow encoding cannot represent cannot be passed to it (the library API takes `std::filesystem::path` and has no such limit).
- **System-call failures are tested only where a test can cause them**: a full disk or a file-size limit for real, and a failed sync of the write-ahead log by injection. Failures of `pread`, `ftruncate`, and the snapshot's and directory's syncs are not injected, so their handling is reviewed rather than tested (see [Testing](building.md#tests)).

## Roadmap

Reasonable, currently-unimplemented future work:

- Reopening a closed accounting period (deliberately unsupported today: `Open → Closed` is one-way)
- Incremental closing-entry validation, which would remove the need for the closing-entry cap
- Richer fiscal-period abstractions (e.g. named fiscal calendars) built on top of the existing `Period` primitive
- Additional reporting capabilities (e.g. comparative periods, cash flow statement)
- Performance work on full-history replay in `generateAsOf`/`generateForPeriod`, if a future use case demonstrates it's actually needed

None of the above is implemented today.

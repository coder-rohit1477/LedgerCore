# Building and testing

Build options, using LedgerCore as a library, the test suite, CI, and fuzzing. The short version is in the [README](../README.md#quick-start).

## Building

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
| `LEDGERCORE_BUILD_BENCHMARKS` | `OFF` | builds `ledgercore-engine-benchmarks` (Google Benchmark, pinned by SHA-256) and `ledgercore-loadgen`, and registers a short smoke run of each with CTest; see [`docs/benchmarks.md`](benchmarks.md). CI turns it on in the GCC `Release` and Windows jobs |
| `LEDGERCORE_INSTALL` | `ON` when LedgerCore is the top-level project, `OFF` when included by another project | installs the engine library as the `LedgerCore` CMake package |

## Using LedgerCore as a Library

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

The package version comes from `project()`, with same-major-version compatibility: version 1.2.0 satisfies a request for `1.0`, `1.1`, or `1.2`, but not `1.3` or `2.0`. The installed tree contains no absolute paths, so it can be copied or moved; [`tests/package/`](../tests/package) verifies this by installing, moving the tree, then building and running an external consumer against it. A LedgerCore build directory can also be used without installing, via `-DLedgerCore_DIR=<build-dir>`.

**In-tree.** `add_subdirectory()` or `FetchContent` provides the same `LedgerCore::ledgercore` target (and the individual `ledgercore_<module>` targets) without installing anything; tests, the GoogleTest download, and install rules are off by default in this mode:

```cmake
add_subdirectory(LedgerCore)
target_link_libraries(my_app PRIVATE LedgerCore::ledgercore)
```

The libraries are static. Building them into a shared library needs position-independent code (`-DCMAKE_POSITION_INDEPENDENT_CODE=ON` when building LedgerCore).

Debug libraries carry a `d` suffix (`ledgercore_domaind.lib`, `libledgercore_domaind.a`), so a Debug and a Release build can be installed into the same prefix, and `find_package` picks the one matching the consumer's configuration. With MSVC, a consumer must use the same configuration (Debug or Release) and the same runtime library as the LedgerCore build it links: MSVC refuses to link mixed `_ITERATOR_DEBUG_LEVEL` or `RuntimeLibrary` values (error LNK2038). LedgerCore uses CMake's default runtime — the DLL runtime, `/MD` (Release) and `/MDd` (Debug); a project using the static runtime (`/MT`) builds LedgerCore with the same `CMAKE_MSVC_RUNTIME_LIBRARY`.

Journal entry dates are supported from 1900-01-01 up to (not including) 2200-01-01 UTC — the range the snapshot format's nanosecond timestamps can represent with margin. The CLI and persistence reject dates outside it rather than clamping them.

## Tests

**959 tests** with the server enabled (933 without it), all passing, plus 4 benchmark smoke runs when the benchmarks are built (963 in CI's GCC `Release` job; 949 on Windows): 957 GoogleTest cases (one, a `/dev/full` write-failure test, is skipped where that device does not exist, e.g. macOS; thirteen POSIX-only tests — a real `EFBIG` write failure, of the log, of a data directory (alone, in the middle of concurrent writes, and while writing a checkpoint's snapshot), of the service, and of the API, a `SIGKILL`-ed log writer, two `SIGKILL`-ed CLI tests, and the four tests of the server process — are not built on Windows), organized as one executable per module (two for the CLI) plus a single smoke test, and 2 CMake package tests.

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

## Continuous Integration

GitHub Actions ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml)) runs on every push to `main` and every pull request, on `ubuntu-24.04` and `windows-2022`. Any configure, build, or test failure, sanitizer report, or clang-tidy finding fails the run. The GCC, sanitizer, and MSVC builds use `-DLEDGERCORE_WARNINGS_AS_ERRORS=ON`, so any compiler warning in project code fails them as well; the warning count is still written to the job summary. Every job but fuzzing builds the server too (`-DLEDGERCORE_BUILD_SERVER=ON`).

| Job | Toolchain / configuration | Checks |
|---|---|---|
| Build and test | GCC, `Release`, warnings as errors, benchmarks built and smoke-run | configure, build, full CTest suite, `strace` checks that each save syncs the file, renames, then syncs the directory, that each write-ahead log append is synced before the next, and that each data directory change is synced before it returns, source tree left clean |
| ASan + UBSan | GCC, `Debug`, `-DLEDGERCORE_SANITIZE=ON`, warnings as errors | confirms both sanitizers are compiled in and linked, then the full CTest suite (with LeakSanitizer) |
| TSan | GCC, `Debug`, `-DLEDGERCORE_SANITIZE_THREAD=ON`, warnings as errors | confirms ThreadSanitizer is compiled in and linked, then the full CTest suite; any data race fails the test that hits it |
| Coverage | GCC, `Debug`, `-DLEDGERCORE_COVERAGE=ON`, warnings as errors | the full CTest suite (serially), then a gcovr report of `src/`: the summary and per-file table on the run page, the HTML report as an artifact; fails below 94% of lines, 99% of functions, or 85% of branches (exception-only branches excluded) |
| Docker image | `docker build` of the repository's [`Dockerfile`](../Dockerfile) | runs the image, creates accounts and posts an entry from the host, checks that a retry is answered `200` without posting twice, then that `docker stop` exits 0 |
| Static analysis | clang-tidy 18 with [`.clang-tidy`](../.clang-tidy) | every `src/**/*.cpp` file and project headers; any finding is an error |
| Windows | MSVC (Visual Studio 2022, `windows-2022`), `Release` and `Debug`, warnings as errors, benchmarks built and smoke-run | configure, build, full CTest suite in both configurations, both configurations installed into one prefix and consumed by an external `find_package` project, source tree left clean |
| Fuzzing | Clang 18 + libFuzzer, ASan + UBSan, `-DLEDGERCORE_BUILD_FUZZERS=ON` | replays every seed corpus, then fuzzes each target for 60 s; any crash, sanitizer report, hang, or contract violation fails the job and uploads the failing input |

To reproduce locally, use the build and sanitizer commands above (add `-DCMAKE_BUILD_TYPE=Release` or `Debug` to match CI), and for static analysis:

```sh
cmake -S . -B build-tidy -DCMAKE_CXX_COMPILER=clang++ -DLEDGERCORE_BUILD_SERVER=ON
find src -name '*.cpp' | xargs clang-tidy -p build-tidy --quiet
```

## Fuzzing

Five coverage-guided [libFuzzer](https://llvm.org/docs/LibFuzzer.html) targets in [`fuzz/`](../fuzz) cover the inputs LedgerCore accepts from outside:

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

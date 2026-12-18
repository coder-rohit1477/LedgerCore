# LedgerCore design

This document explains how LedgerCore is built and why. For every major
decision it gives the alternatives that were rejected, the reasons, and
the cost of the choice. It is about decisions. The module map, the
accounting model, and the API reference are in the
[README](architecture.md). Measurements are in
[benchmarks.md](benchmarks.md).

Contents:

1. [Goals and non-goals](#1-goals-and-non-goals)
2. [The system in one picture](#2-the-system-in-one-picture)
3. [Correctness of the ledger](#3-correctness-of-the-ledger)
4. [Durability](#4-durability)
5. [Exactly-once postings](#5-exactly-once-postings)
6. [Concurrency: group commit](#6-concurrency-group-commit)
7. [The HTTP API](#7-the-http-api)
8. [Failure model](#8-failure-model)
9. [How it is verified](#9-how-it-is-verified)
10. [Limits, and what would change at scale](#10-limits-and-what-would-change-at-scale)

## 1. Goals and non-goals

**Goals, in priority order:**

1. **The books are never wrong.** Every posted entry balances, every
   balance is derived from posted entries, and no sequence of calls can
   leave a partially applied change.
2. **An acknowledged change is never lost.** If a change was reported as
   made, it survives a process crash, a kernel panic, and a power loss.
   Changes that were never reported may or may not survive, but never as
   a corrupted record.
3. **Retries are safe.** A client that does not know whether its request
   succeeded can send it again, and it is posted at most once.
4. **Throughput comes from concurrency, not from relaxing 1–3.**

**Non-goals:**

- replication or high availability (one process owns one data
  directory);
- authentication (the server binds to loopback and expects an
  authenticating proxy in front);
- multi-currency conversion, tax, and regulatory features.

The [limits section](#10-limits-and-what-would-change-at-scale) says what
would change if these became goals.

## 2. The system in one picture

The write path of a data directory, which the CLI (`--data-dir`) and the
HTTP server both use:

```
 caller ──► wait for a turn (FIFO) ──► check against the working copy
                                         (posting::prepare: every rule)
                                      ──► apply to the working copy
                                      ──► queue the encoded record
        ◄── return  ◄── wait until durable
                              ▲
   leader (one waiting caller, whoever finds no sync in progress):
     write every queued record ── one pwrite ──► wal-(N+1)
     sync                      ── fsync / F_FULLFSYNC / FlushFileBuffers
     replay the batch into the durable copy   (the same code recovery runs)
     wake everyone the batch made durable

 readers ──► shared lock ──► durable copy   (never wait for a sync)
```

On disk a data directory holds three things:

- `snapshot-N`: the ledger after changes 1..N;
- `wal-(N+1)`: every change since that snapshot;
- `LOCK`: held exclusively by the one process that has the directory
  open.

Opening the directory loads the newest snapshot and replays the log over
it.

## 3. Correctness of the ledger

### Money is a 64-bit integer of minor units

**Decision.** `Money` is `std::int64_t` cents (minor units) plus a
currency. Every operation checks for overflow before it executes,
including negating `INT64_MIN`. Formulas use exact `Rational`s.
Amounts cross the API as decimal strings (`"12.50"`); JSON numbers are
refused.

**Rejected alternatives:**

- `double`, because 0.1 + 0.2 ≠ 0.3 and the error compounds;
- an arbitrary-precision decimal library, because it is slower, it adds a
  dependency, and 64 bits of cents (±92 quadrillion) is far beyond any
  single ledger;
- JSON numbers in the API, because most JSON parsers read them as
  doubles.

**Cost:** each currency's minor unit is fixed; fractional cents need a
different unit.

### One mutation path, validate then commit

**Decision.** The only way to change a `Ledger` is `posting::post`. It is
split into two steps:

- `prepare`, which runs every check and changes nothing;
- `commit`, which applies a prepared posting. It refuses if the chart or
  the ledger changed since `prepare`.

`Ledger` grants mutation to `posting::commit` alone, through a `friend`
declaration, so the compiler enforces this rather than convention.
`posting` is also the code that closing entries and snapshot loading go
through.

**Rejected alternative:** validating in each caller. Every new caller
would then be a chance to skip a rule; with one path, a rule enforced in
one place holds everywhere.

**Consequence:** group commit needed no new validation code. A change is
checked by `prepare` against the working copy, the same as any other
caller (see [section 6](#6-concurrency-group-commit)).

### Store history, derive balances

**Decision.** Snapshots and log records store the chart, the posted
entries, the accounting periods, and the computed-account definitions;
they never store balances. Loading replays every entry through
`posting::post`.

**Rejected alternative:** storing balances. Loading would be faster, but
a stored balance can disagree with the history it claims to summarize,
and a hand-edited file could make the books not balance.

**Cost:** replay time. A 1M-entry snapshot (65 MB) loads in about
0.6 s, a measurement in the [README](features.md#engineering-highlights).
Checkpoints keep the log short, so the time to open stays bounded by the
snapshot.

## 4. Durability

### Check, log, sync, then make visible

**Decision.** A change becomes visible to readers, and its caller gets an
answer, only after its log record is on stable storage. A change that
fails its checks is never logged.

**Rejected alternative:** apply in memory first, then log. That
acknowledges changes a crash can take back, and the log would need to
record failures too.

**What "stable storage" means here:**

| Platform | Call | Why |
|---|---|---|
| Linux | `fsync` | |
| macOS | `fcntl(F_FULLFSYNC)` | plain `fsync` only reaches the drive's volatile cache |
| Windows | `FlushFileBuffers` | |

### The snapshot is written durably

**Decision.** Saving a snapshot takes four steps:

1. write a temporary file;
2. sync it;
3. rename it over the target;
4. sync the directory, so the rename itself survives a power loss.

A rename without the syncs is atomic only against *process* crashes.
After a power loss, ext4 (`data=writeback`) or XFS may persist the rename
before the data, which leaves a truncated snapshot where the previous
good one used to be. CI checks the order of these calls with `strace`.

### Log records: two checksums each

**Decision.** Each record has a 20-byte header followed by the payload:

- the header carries a CRC32C of itself, the payload length, a sequence
  number, and a CRC32C of the payload;
- the payload is one snapshot-format line.

The format is documented byte by byte in
`src/persistence/src/WalFormat.h`.

Recovery must tell two cases apart:

- **A torn tail.** The last append was interrupted before it was
  acknowledged. Dropping it is safe.
- **Corruption of acknowledged data.** This must never be dropped
  silently.

With one checksum over the whole record, a damaged *length* field in the
middle of the log could point past the end of the file and look like a
torn tail, silently discarding every acknowledged record after it. A
separately checksummed header makes the length trustworthy before it is
used.

The rule: a record that fails to validate is a torn tail only if
everything after it is zero (a filesystem may zero-fill a half-written
extent). Anything else is `WalCorruptionException`, and the file is left
exactly as it was.

**Rejected alternative:** repairing or skipping damaged records. That
would trade a loud failure for silently wrong books.

**Inherent limits,** shared by every write-ahead log:

- damage to the payload of the very last record is indistinguishable
  from a torn append, so that record is dropped;
- an append interrupted before its acknowledgement may still be
  recovered if its bytes reached the disk.

So a caller whose request failed must treat its outcome as *unknown*, not
*failed*. Idempotency keys exist to resolve exactly this
([section 5](#5-exactly-once-postings)).

### Crash-only after an I/O failure; never retry a sync

**Decision.** If a log write or sync fails:

- every change not yet durable fails, with an "outcome unknown" error;
- the directory refuses every further change;
- the server reports `503` on `/readyz` and exits with code 1, so a
  supervisor restarts it.

Reopening reads what is actually on disk.

**Rejected alternative:** retrying the `fsync`. On Linux a failed
`fsync` may already have dropped the dirty pages and marked them clean,
so a retry can report success for data that was lost (the PostgreSQL
"fsyncgate" problem, 2018). After a failure, the in-memory state and the
disk may disagree in ways the process cannot see. Restarting and
recovering from the disk is the only answer that is always right.

### Checkpoints are a state machine that can stop anywhere

**Decision.** `checkpoint()` runs three steps:

1. write `snapshot-M` for the current change M;
2. create an empty `wal-(M+1)`;
3. remove the files these supersede.

Opening the directory recognizes the state each step can be interrupted
in, and completes it:

- a snapshot without its next log gets one;
- superseded files are removed.

Two failures are handled differently:

- **The snapshot cannot be written** (so `snapshot-M` does not exist):
  the directory carries on, still using its current log.
- **The snapshot exists but the next log cannot be created:** the
  directory stops. Opening would treat the current log as superseded, so
  appending to it would lose changes.

Both cases are tested.

### Recorded time is logged, not re-read

**Decision.** Every posting records when the ledger accepted it, in
addition to its business date. That is the question an audit asks of a
backdated entry. The time:

- is read once, before the record is logged;
- is written into the record, so replay reproduces it exactly;
- is truncated to microseconds, which every platform's clock represents
  exactly;
- never goes backwards. If NTP steps the clock back, the next time is
  still strictly later, and loading refuses an earlier one even from a
  hand-edited file.

**Rejected alternative:** reading the clock during replay. Every
recovery would then rewrite history.

## 5. Exactly-once postings

**The problem.** A client posts an entry, and the connection drops
before the reply. The entry may or may not be durable (see the inherent
limits above). Retrying blindly can post it twice, and not retrying can
lose it.

**Decision: idempotency keys, compared with the full request.**

- A posting may carry a key; over HTTP the `Idempotency-Key` header is
  required.
- A posting whose key is already in the ledger *with the same request*
  (the same entry and the same `reverses` link) is answered with the
  original posting (`200`, `Idempotent-Replayed: true`) and is not
  logged, because it changes nothing.
- The same key with a *different* request is refused (`409`). That is a
  client bug, or two clients sharing keys, and answering with the earlier
  result would hide it.

**Keys are ledger state, not a cache.** Keys are stored with their
postings in the snapshot and the log, so they survive crashes and
checkpoints, and they never expire.

**Rejected alternative:** a time-limited deduplication cache, as many
payment APIs use. That is simpler, but a retry after the window posts
twice, and the cache is lost on restart unless it too is made durable.

**Cost:** one key per posting is kept for the life of the ledger.

**A retry waits for durability.** With group commit, the original
posting may still be waiting for its sync when the retry arrives. The
retry is answered only once everything queued before it is durable,
because otherwise a crash could take back a posting the client has
already been told about twice. A test catches the version of the code
that answers early.

**Corrections are reversals, not deletes.** A reversal is the exact
mirror of the original posting: the same lines on the other side, dated
no earlier. It is linked to the original, and each posting can be
reversed once. History is append-only, so an audit trail falls out of
the design rather than being added to it.

**Evidence.** Two end-to-end tests `SIGKILL` real processes:

- **The CLI:** killed 25 times, mid-command and mid-checkpoint.
- **The server:** killed four times while 16 clients post and retry
  through connection failures and `503`s.

In both, every key ends up posted exactly once, as the entry its client
was told about. Without keys, the server test's mutation produces
duplicates and fails.

## 6. Concurrency: group commit

**The baseline problem.** A sync takes about 4 ms on the measured
machine. With one lock held through each sync, the service topped out at
about 250 postings per second whatever the number of clients, and
`std::mutex` let one thread starve the others for over 6 seconds
([baseline](benchmarks.md#durable-writes-the-baseline)).

**Decision: leader/follower group commit, FIFO turns, two copies of the
ledger.**

- **Turns in arrival order.** Changes must be checked against every
  change before them: a ledger has one order of postings. A FIFO lock
  gives each waiter its own condition variable and hands the lock
  directly to the longest waiter. During its turn a change is checked,
  applied to the *working copy*, and queued. **A turn does no I/O.**
- **The leader.** A caller waiting for durability becomes the leader if
  no sync is in progress. It writes the whole queue with one `pwrite`,
  syncs once, and wakes the batch. Changes that arrive during the sync
  form the next batch, so the batch size adapts to the load with no
  timer.
- **Two copies.** Readers see only the *durable copy*. After each sync,
  the leader replays the batch's records into it with `applyChange`, the
  same function recovery runs on open. So the ledger served is, by
  construction, the ledger a restart would recover. Readers take a shared
  lock and wait only for that replay, measured in microseconds, never for
  a sync.

**Rejected alternatives:**

| Alternative | Why not |
|---|---|
| One copy, checked against durable state plus an overlay of pending changes | It re-implements the engine's rules (balances, period locks, idempotency, reversal checks) outside the engine, and it would drift from them. Two copies reuse the engine unchanged. |
| One copy, readers see changes before they are durable | Readers could act on a posting that a crash then takes back. |
| A batching timer (wait up to *t* for company, like PostgreSQL's `commit_delay`) | It adds latency for everyone to help throughput at low concurrency. Off by default in PostgreSQL too; not needed here, since batches form naturally under load. |
| `std::mutex` for turns | Same throughput, but at 64 clients the p99 was 107 ms against 48 ms with FIFO, and the maximum 185 ms against 53 ms. Measured, then kept for the tail latency. |
| Writing each record during its turn, leaving only the sync to the leader | The first version did this, and measuring found that on APFS a `pwrite` waits for an `F_FULLFSYNC` of the same file in progress (3.2 ms against 15 µs). Every turn stalled behind the sync, capping throughput at 1,587/s. Moving all writes into the leader raised it to 8,035/s. |

**Result:** 8,035 durable postings per second at 64 clients, against 250
before, about 32 postings per sync. The median stays at two syncs (8 ms)
from 4 to 64 clients, and every client gets an even share.

**Costs:**

- the ledger is held twice in memory;
- a single client gains nothing, since it has no one to share a sync
  with;
- the HTTP server batches at most as many requests as it has worker
  threads (`--threads`, default 8).

**Failure.** A failed write or sync fails every change in the batch and
every change queued behind it, all as "outcome unknown". The directory
then stops (section 4). A change refused during its turn, by its own
checks or because its record is too large for the log, changes nothing
and does not stop the directory, because it never touched the log.

**Requests that read the ledger are built during their turn.** A
reversal is built from its original, and a closing entry from the
balances it closes. Both are built inside the turn, against the working
copy, through `submit(BuildPosting)`. Otherwise a request built from the
durable copy could miss a change that is queued but not yet durable, and
build the wrong entry.

## 7. The HTTP API

**Decision: a protocol-independent core.** `server::Api` maps a
request value to a response value and knows nothing about sockets. The
HTTP adapter (cpp-httplib) is thin. Every endpoint and error code is
tested without a network, and a separate set of tests runs the real
process.

**Decision: strict input.** Unknown JSON fields, unknown query
parameters, and JSON numbers for money are all refused with `400`. Silently ignoring a
misspelled field (`"debitt"`) would post something other than what the
client meant.

**Decision: everything is bounded.**

- worker threads;
- the queue of accepted connections;
- request body size;
- read and write timeouts;
- page size for the journal.

An overloaded server refuses work instead of growing without limit.

**Decision: dependencies pinned by hash.** cpp-httplib and nlohmann/json
are fetched only when the server is built, pinned by SHA-256, and are
header-only. The engine and CLI build with no third-party code.

**Lifecycle.**

- `/healthz` reports that the process is up, and `/readyz` that it is
  serving.
- SIGTERM finishes the requests in flight, then checkpoints.
- A log failure exits with code 1, for the supervisor to restart the
  process.

## 8. Failure model

| Failure | What happens | Evidence |
|---|---|---|
| Process killed mid-change | Changes that returned are recovered; one that was in flight may or may not be | CLI killed 25×, server killed 4× under 16 clients; `WriteAheadLogTest.AcknowledgedRecordsSurviveTheWriterBeingKilled` |
| Power loss | As above, provided the storage honours its sync | The order write → sync (log), write → sync → rename → sync directory (snapshot) is checked by `strace` in CI |
| Torn final log record | Removed on open, and the removal is synced before the next append | `WalFormatTest.EveryTruncationRecoversExactlyTheCompleteRecords`, `…ZeroFillAfterAnyTruncationNeverLosesOrInventsARecord` |
| Bit flip in acknowledged data | `WalCorruptionException`; nothing repaired | `WalFormatTest.EveryBitFlipBeforeTheLastRecordIsCorruption`, `…ADamagedLengthMidLogIsCorruptionNotATornTail` |
| Disk full / write error (`EFBIG`) | Every undurable change fails (outcome unknown); the directory stops; a restart recovers every acknowledged change | `DataDirectoryConcurrencyTest.ALogFailureDuringConcurrentWritesLosesNothingAcknowledged`, `ServerProcessTest.ALogFailureStopsItAndARestartRecoversTheAcknowledgedPostings` |
| `fsync` error | Same as a write error, and never retried: every writer waiting on the sync fails, and no one leads another | Injected below the log (`SyncFailureForTesting`): `WriteAheadLogTest.AFailedSyncIsNeverRetriedAndBreaksTheLogUntilItIsReopened`, `DataDirectoryConcurrencyTest.ASyncFailureFailsEveryWaitingWriterAndIsNeverRetried`; both catch a retrying log |
| Checkpoint interrupted at any step | Completed on open | `DataDirectoryTest.ACheckpointInterrupted…` (two tests) |
| Checkpoint fails | Before its snapshot exists: carries on. After it exists: stops. | `DataDirectoryTest.ACheckpointWhoseSnapshotCannotBeWrittenLeavesTheDirectoryUsable`, `…ACheckpointThatFailsAfterItsSnapshotStopsTheDirectory` |
| Client retries after a lost reply | Answered with the original posting, once it is durable | `DataDirectoryConcurrencyTest.ConcurrentRetriesOfOneKeyPostItExactlyOnce`, `ServerTest.ConcurrentClientsPostEachKeyExactlyOnce` |
| Out of memory mid-change | All-or-nothing: no observable state changes | The exception-safety binary fails each allocation of each operation in turn |
| Second process opens the directory | Refused while the first holds `LOCK` | `DataDirectoryTest.ADirectoryIsHeldExclusivelyWhileOpen`, `ServerProcessTest.SigtermStops…AnotherInstanceCannotShareTheDirectory` |
| Hostile input (snapshot, formula, JSON) | An ordinary error, within explicit depth and size limits | Five libFuzzer targets in CI; limit tests at and beyond every bound |

## 9. How it is verified

Each layer of checking catches what the others cannot:

- **Invariant tests.** Test names state accounting properties (balance,
  atomicity, replay equality), not code paths.
- **Crash tests on real binaries.** `SIGKILL` at arbitrary moments, then
  a check that everything acknowledged survived.
- **`strace` in CI.** A change acknowledged without a sync passes every
  other test, because a killed process does not lose the page cache.
  Only checking the system calls catches it, and CI does, verified
  against a mutant that skips the sync.
- **Sanitizers.**
  - ASan, UBSan and LeakSanitizer run the whole suite.
  - ThreadSanitizer runs it too, including clients racing over real
    sockets.
- **Fault injection.** A sync failure is the one I/O failure a test cannot
  make the OS produce, and it is the one whose handling matters most.
  `LockedFile::sync()` has a test-only seam (one atomic load per sync) that
  fails the next sync and counts every call, so a test can prove the sync
  was never retried.
- **Mutation testing.** Deliberate bugs check that the tests can fail:
  answering a retry early, building requests from the durable copy, a
  leader that writes nothing, a checkpoint that does not stop after its
  snapshot, a log that retries a failed sync. Each one is caught.
- **Coverage.**
  - Measured in CI, with a floor: 95% of lines, 99% of functions, 87%
    of branches in `src/`.
  - The gaps are listed in [building.md](building.md#tests): mostly system calls failing in
    ways a test cannot cause.
- **Fuzzing.** libFuzzer on every input format.
- **Portability.**
  - GCC, Clang and MSVC, all with warnings as errors.
  - The installed CMake package is consumed by an external project in CI.

## 10. Limits, and what would change at scale

| Limit | Why it is acceptable now | What would change |
|---|---|---|
| One process per data directory, no replication | A single-node engine; the guarantees are about one disk | Replicate the log (Raft or primary/backup) and acknowledge only when a quorum has it durable. The log is already the unit of replication. |
| The ledger is held in memory, twice | Group commit's price for reusing the engine unchanged | Page the history to disk and keep only balances and recent state in memory. Or check against one copy plus a bounded overlay, if the engine grew a way to validate against a view. |
| A checkpoint rewrites the whole snapshot | Simple, and safe at every step | Incremental (delta) snapshots, or a log-structured store with compaction. |
| Opening replays the log since the last snapshot | Checkpoints bound it | Checkpoint on a log-size threshold in the background, off the turn. |
| Fault injection covers only the log's sync | Write failures are tested for real (`EFBIG`, `/dev/full`), and a sync failure is injected below the log, the one failure the OS cannot be made to produce | Extend the seam to `pread`, `ftruncate`, the snapshot's sync, and the directory sync, or put every system call behind a file-system interface (as RocksDB's `FileSystem`) so a test can fail any of them. |
| One client gets one sync per posting | Batching needs concurrency | Client-side batching (several postings per request), which is atomic and cheaper than any server-side delay. |
| No authentication | Loopback by default, documented | Authentication at the proxy, or mTLS; per-tenant keys would also scope idempotency keys. |
| A single ledger per process | The domain model is one set of books | Partition by ledger (tenant): each with its own directory, log, and group commit; no cross-ledger transactions. |

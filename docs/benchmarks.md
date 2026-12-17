# Benchmarks

What a durable posting costs, where the time goes, and how throughput and
latency behave as concurrent clients are added: first the **baseline**,
measured before any optimization of the write path, then the same
measurements after **group commit**, which the baseline argued for.

## Summary

| Clients | Before: per second | Before: p50 / p99 | Group commit: per second | Group commit: p50 / p99 |
|---:|---:|---:|---:|---:|
| 1 | 250 | 4.0 / 5.1 ms | 252 | 4.0 / 5.1 ms |
| 4 | 250 | 4.0 ms / 5.2 ms ¹ | 547 | 8.0 / 9.2 ms |
| 16 | 251 | 4.0 ms / 3.2 s ¹ | 2,049 | 8.0 / 9.3 ms |
| 64 | 250 | 4.0 ms / 6.2 s ¹ | **8,035** | 8.0 / 9.9 ms |
| 64, over HTTP | 250 | 257 / 264 ms | **7,335** | 8.7 / 11.6 ms |

Durable postings through `LedgerService` (in process) unless marked; the
median of 3 rounds of 5 s each (details below). ¹ Before group commit, the
in-process median hid starvation: some clients completed no posting at all
in 5 s.

**The baseline** found two problems:

- **The sync is the bottleneck, and it was not shared.** The engine
  validates and applies a posting in **0.2–0.4 µs**; making it durable takes
  **4 ms**. Each posting held the write lock through its own sync, so every
  durable path topped out at **about 250 postings per second** -- the rate
  of a bare sync -- whether 1 client or 64 was sending. Over HTTP, latency
  grew as 4 ms × clients.
- **In process, the write lock starved clients.** With several threads
  calling `LedgerService::submit` back to back, some finished **no**
  postings in 5 seconds and waited over 6 seconds, while one finished over
  a thousand: `std::mutex` makes no fairness promise, and the thread that
  just released it usually takes it straight back. The HTTP server hid
  this, because each worker spends a network round trip between postings.

**Group commit** fixes both:

- **Throughput grows with concurrency:** 8,035 postings per second at 64
  clients, **32×** the baseline, because one sync now makes a whole batch
  durable (about 32 postings per sync at 64 clients).
- **Latency no longer grows with the queue.** The median is two syncs
  (8 ms) from 4 to 64 clients: a request waits for the sync in progress,
  then for its own.
- **Every client gets an even share:** 617–670 postings per client at 64
  clients, where the baseline had 0–727.
- **One client gains nothing,** as expected: it cannot share a sync with
  anyone, so it still pays one sync per posting.

How it works, and what measuring it changed, is under
[Group commit](#group-commit) below.

## Environment

| | |
|---|---|
| Machine | Apple M5 (10 cores), 16 GB, internal SSD (APFS) |
| OS | macOS 27.2.1 (baseline); macOS 27.3 (group commit) |
| Compiler | Apple clang 21.0.0, `Release` (`-O3`), `LEDGERCORE_BUILD_SERVER=ON` |
| Durability | `fcntl(F_FULLFSYNC)`: what the log uses on macOS, a flush through the drive's cache to stable storage. A plain `fsync` on macOS does not reach stable storage. |
| Date | 2026-12-17, LedgerCore 1.1.0: the baseline at `main` `7cf166b` plus the benchmark harness; group commit on the `feat/group-commit` branch |

These are one machine's numbers. The absolute figures, above all the sync
time, depend on the storage device and the platform's flush primitive:
Linux `fdatasync` on a local NVMe drive is often much faster than
`F_FULLFSYNC`, and on network block storage much slower. The *shape* is
what carries over: throughput is capped at one posting per sync.

## Reproducing

```sh
cmake -S . -B build/bench -DCMAKE_BUILD_TYPE=Release \
      -DLEDGERCORE_BUILD_SERVER=ON -DLEDGERCORE_BUILD_BENCHMARKS=ON
cmake --build build/bench --parallel

# In-memory engine costs (Google Benchmark)
build/bench/bench/ledgercore-engine-benchmarks \
    --benchmark_repetitions=5 --benchmark_report_aggregates_only=true

# Durable throughput and latency (fresh data directories under --dir, removed afterwards)
build/bench/bench/ledgercore-loadgen --target sync    --dir /tmp/lc-bench --seconds 5
build/bench/bench/ledgercore-loadgen --target service --dir /tmp/lc-bench --seconds 5 --clients 1,4,16,64
build/bench/bench/ledgercore-loadgen --target http    --dir /tmp/lc-bench --seconds 5 --clients 1,4,16,64
```

`--dir` must be on the storage you want to measure. A RAM disk or a
`tmpfs` measures nothing useful.

CI builds the benchmarks and runs each one for a fraction of a second
(`LedgerCoreBench.*` in CTest), to keep them building and working. CI does
not publish or gate on their numbers, because shared CI runners are too
noisy for timings to mean anything.

## Engine (in memory)

Google Benchmark, 5 repetitions. The table shows the median and the
coefficient of variation across repetitions. The chart has 5 groups of 10
leaf accounts, and entries have 2 or 4 lines spread over the leaves and a
year of dates.

| Benchmark | Median | CV | Rate |
|---|---:|---:|---:|
| `post` (validate and apply one entry) | 230 ns | 9.5% | 4.3 M/s |
| `post` with an idempotency key (validated and indexed) | 409 ns | 1.2% | 2.4 M/s |
| `submit`, a retry (found by key, compared, answered) | 15.5 ns | 0.2% | 65 M/s |
| Trial balance, cumulative: 1,000 / 10,000 / 100,000 entries | 1.67 / 1.69 / 1.68 µs | ≤ 0.7% | — |
| Trial balance as of a date: 1,000 / 10,000 / 100,000 entries | 0.019 / 0.165 / 1.63 ms | ≤ 0.7% | 61 M entries/s |
| Load a snapshot: 1,000 / 10,000 / 100,000 entries (0.1 / 1.0 / 10.4 MB) | 0.80 / 7.8 / 80 ms | ≤ 0.9% | 1.25 M entries/s |

What these show:

- **A cumulative trial balance costs the same at 100 entries or 100,000.**
  It reads the ledger's running balances, so its cost depends on the
  number of accounts, not on the length of the history.
- **A trial balance as of a date is linear in the history,** at about
  60 million entries per second. It replays the journal up to the cutoff.
- **Loading is linear, at about 1.25 million entries per second.** Every
  entry is re-validated through the posting engine; nothing is trusted
  because it came from disk. A 100,000-entry restart takes 80 ms.
- **`post` varies more (9.5%) than the rest** because the ledger keeps
  growing during the benchmark, and its storage occasionally reallocates.
- **The key benchmark times the key's construction too.** Every real
  request validates its key, and timing it separately with
  `PauseTiming` would cost more than the work being measured.

## Durable writes: the baseline

`ledgercore-loadgen` runs closed-loop clients. Each client thread sends a
request, waits for the answer, and sends the next. Every request is a new
two-line posting with its own idempotency key, so every request is logged
and synced before it is answered.

Each run lasts 5 seconds after a 1-second warm-up, on a fresh data
directory. Throughput counts the requests completed inside the window.
Latency samples every request completed after the warm-up, including any
request still in flight when the window ends. Leaving those out would
drop exactly the slowest requests; an earlier version of the generator
did, and that hid the starvation described below.

The table is the median of 3 rounds; the per-second range across rounds
is in brackets. The last column is the fewest and the most postings any
single client completed in the window, across all rounds.

| Target | Clients | Per second | p50 | p99 | p99.9 | Max | Per client: fewest / most |
|---|---:|---:|---:|---:|---:|---:|---:|
| `sync` (raw: append 200 bytes, sync) | 1 | 251 (250–252) | 4.0 ms | 5.1 ms | 8.1 ms | 8.4 ms | — |
| `service` (`LedgerService::submit`) | 1 | 250 (250–252) | 4.0 ms | 5.1 ms | 8.0 ms | 8.4 ms | — |
| | 4 | 250 (250–251) | 4.0 ms | 5.2 ms | 4.2 s | 6.0 s | **0** / 1,159 |
| | 16 | 251 (251–252) | 4.0 ms | 3.2 s | 6.1 s | 6.1 s | **0** / 839 |
| | 64 | 250 (250–252) | 4.0 ms | 6.2 s | 6.2 s | 6.2 s | **0** / 727 |
| `http` (`POST /v1/entries`, loopback, keep-alive) | 1 | 249 (248–250) | 4.0 ms | 5.1 ms | 8.0 ms | 8.2 ms | — |
| | 4 | 251 (250–251) | 16 ms | 17 ms | 24 ms | 24 ms | 312 / 314 |
| | 16 | 250 (250–250) | 64 ms | 72 ms | 72 ms | 72 ms | 78 / 79 |
| | 64 | 250 (250–251) | 257 ms | 264 ms | 265 ms | 265 ms | 19 / 20 |

How to read it:

- **`sync` is the ceiling.** It uses the log's own file primitive
  (`LockedFile::writeAt` and `sync`) with no engine and no locks. The
  `service` and `http` rows reach it with one client. Validation, encoding
  the record, applying it, JSON and HTTP together are lost in the sync
  time.
- **Adding clients only lengthens the queue.** Throughput stays at about
  250 per second, so in a closed loop each client waits for all the
  others' syncs: 4 ms × clients. The `http` rows show exactly that, and
  every client gets an equal share.
- **The `service` rows' median is misleading on its own.** The median
  stays at 4 ms because most completed requests come from the one or two
  threads that keep winning the lock. The p99, the max and the per-client
  counts show the rest: clients that completed nothing at all during the
  run.

## Group commit

### Design

- **Turns, in arrival order.** Concurrent changes take turns, served by a
  FIFO lock: each waiter waits on its own condition variable, and the lock
  is handed directly to the longest waiter. During its turn a change is
  checked against every change before it, made to a *working copy* of the
  ledger, and queued. A turn does no I/O.
- **One write and one sync per batch.** A caller whose change is queued
  waits until it is durable. Whichever waiting caller finds no sync in
  progress becomes the leader. It writes every queued change to the log
  with a single `pwrite`, syncs once, and wakes everyone that batch made
  durable. Changes queued while it syncs form the next batch.
- **Readers see only durable changes.** Readers read a second, *durable
  copy* of the ledger. After each sync, the leader replays the batch's
  records into it with `applyChange`, the same code that recovers the log
  when a directory is opened. So the ledger served is, by construction, the
  ledger a restart would recover. Readers wait only for that replay
  (microseconds), never for a sync.
- **A failed write or sync fails the whole batch.** Every change not yet
  durable gets an error saying its outcome is unknown, and the directory
  stops (crash-only, as before).
- **Requests built from the ledger are built during their turn.** A
  reversal is built from its original, and a closing entry from the
  balances it closes, against the working copy during the change's turn.
  So nothing can change between building a request and posting it, even
  when the change it depends on is not yet durable.

The cost of the second copy is memory: the ledger is held twice. The
alternative was to check each change against the durable copy plus an
overlay of pending changes. That would re-implement the engine's rules
outside the engine and could drift from them; two copies reuse the
engine itself.

### What measuring changed

- **Writes moved out of the turn.** The first version wrote each record
  to the log during its turn (without syncing) and left only the sync to
  the leader. It reached 1,587 postings per second at 64 clients, about
  6 postings per sync. The cause: on APFS, a `pwrite` to a file waits for
  an `F_FULLFSYNC` of that file in progress. Measured directly, a 200-byte
  write takes 15 µs normally and 3.2 ms during a sync (a plain `fsync`
  does not block writes, but on macOS it does not reach stable storage
  either). So the turn holder stalled for a whole sync, and every turn
  queued behind it. Making turns pure CPU and having the leader write the
  batch raised 64 clients from 1,587 to 8,035 per second.
- **The FIFO lock was kept for tail latency, not throughput.** With a plain
  `std::mutex` for turns (first version, 64 clients), throughput was the
  same, 1,650 against 1,587 per second. But the p99 was 107 ms against
  48 ms, the maximum 185 ms against 53 ms, and the per-client spread
  115–144 against 123–125.

### Results

The same machine, harness and method as the baseline; 3 rounds.

| Target | Clients | Per second | p50 | p99 | p99.9 | Max | Per client: fewest / most |
|---|---:|---:|---:|---:|---:|---:|---:|
| `sync` (raw: append 200 bytes, sync) | 1 | 252 (250–255) | 4.0 ms | 5.1 ms | 8.1 ms | 8.3 ms | — |
| `service` (`LedgerService::submit`) | 1 | 252 (251–252) | 4.0 ms | 5.1 ms | 8.0 ms | 8.4 ms | — |
| | 4 | 547 (538–549) | 8.0 ms | 9.2 ms | 11.9 ms | 15.8 ms | 669 / 693 |
| | 16 | 2,049 (2,037–2,053) | 8.0 ms | 9.3 ms | 12.4 ms | 16.0 ms | 632 / 648 |
| | 64 | 8,035 (8,005–8,037) | 8.0 ms | 9.9 ms | 14.0 ms | 16.4 ms | 617 / 670 |
| `http` (`POST /v1/entries`, loopback, keep-alive) | 1 | 249 (248–250) | 4.0 ms | 5.2 ms | 7.9 ms | 8.2 ms | — |
| | 4 | 499 (495–503) | 8.0 ms | 9.3 ms | 15.7 ms | 16.1 ms | 618 / 629 |
| | 16 | 1,984 (1,971–2,003) | 8.0 ms | 9.7 ms | 15.7 ms | 15.9 ms | 615 / 626 |
| | 64 | 7,335 (7,285–7,373) | 8.7 ms | 11.6 ms | 16.7 ms | 17.7 ms | 568 / 577 |

### Limits

- **At low concurrency a request takes two syncs.** In a closed loop, all
  clients wake when a batch completes. The first to send again finds no
  sync in progress and syncs alone, and the rest form the next batch. So
  4 clients reach about 2× the baseline, not 4×. A leader that waited
  briefly for company would merge them at the cost of latency for
  everyone; PostgreSQL's equivalent (`commit_delay`) is off by default for
  that reason, and so is this.
- **The HTTP server batches at most as many requests as it has worker
  threads.** The load generator gives the server one thread per client.
  `ledgercore-server` defaults to `--threads 8`, which caps a batch at 8
  postings. Set `--threads` to the expected number of concurrent writers.
- **The ledger is held twice in memory** (see Design).

### How the guarantees are checked

- **Concurrent postings** all survive a reopen, and fewer syncs than
  postings were needed.
- **Concurrent retries** of one key post it exactly once, and every
  answer names a posting already durable.
- **Every concurrent writer gets its turn.**
- **Requests are built against changes not yet durable.** Each builder
  must see exactly the postings before it.
- **A log failure mid-batch** loses no acknowledged posting, and recovers
  none that was never sent.
- **CI's `strace` check** requires each change made by one caller at a time
  to be written and then synced before it returns. A change acknowledged
  without a sync is invisible to every other test: a killed process does
  not lose the page cache.
- **The `SIGKILL` test of the real server** now uses 16 clients, so kills
  land in the middle of large batches.
- **Mutation testing.** Each of these deliberate bugs is caught:
  - returning before durability;
  - answering a retry early;
  - matching retries, or building requests, against the durable copy;
  - a leader that syncs without writing;
  - a leader that syncs only part of the queue;
  - never updating the durable copy;
  - skipping the sync (caught by the `strace` check).

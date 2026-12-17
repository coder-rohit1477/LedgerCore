# Benchmarks

What a durable posting costs, where the time goes, and how throughput and
latency behave as concurrent clients are added. This file is the
**baseline**: it was measured before any optimization of the write path,
so later changes can be judged against it.

## Summary

- **The sync is the bottleneck.** The engine validates and applies a
  posting in **0.2–0.4 µs**, and making it durable takes **4 ms**. A durable
  posting through the service takes the same 4 ms as a bare sync of the
  same storage, so everything else is lost in the measurement.
- **More clients do not add throughput.** Every durable target tops out at
  **about 250 postings per second**, the rate of the raw sync primitive
  alone, whether 1 client or 64 is sending. Each posting holds the write
  lock through its own sync, so syncs cannot overlap or be shared.
- **Over HTTP, latency grows with the queue.** The median is
  4 ms × clients: 16 ms for 4 clients and 257 ms for 64. This is Little's
  law with a fixed service rate, and it is fair: every client gets the
  same share, within one request.
- **In process, the write lock is unfair and starves clients.** With
  several threads calling `LedgerService::submit` back to back, some
  threads finish **no** postings in 5 seconds and wait over 6 seconds,
  while one thread finishes over a thousand. `std::mutex` makes no
  fairness promise: the thread that just released it usually takes it
  straight back. The HTTP server hides this, because each worker spends a
  network round trip between postings.

**What this argues for:** *group commit*. Postings that arrive while a sync
is in progress should share the next sync, so one sync makes a whole
batch durable, and writers should wait in a FIFO queue, so none is
starved. The baseline predicts the gain: at 4 ms per sync, a batch of `n`
postings is `n` times the throughput, until something other than the sync
becomes the limit.

## Environment

| | |
|---|---|
| Machine | Apple M5 (10 cores), 16 GB, internal SSD (APFS) |
| OS | macOS 27.2.1 |
| Compiler | Apple clang 21.0.0, `Release` (`-O3`), `LEDGERCORE_BUILD_SERVER=ON` |
| Durability | `fcntl(F_FULLFSYNC)`: what the log uses on macOS, a flush through the drive's cache to stable storage. A plain `fsync` on macOS does not reach stable storage. |
| Date | 2026-12-17, LedgerCore 1.1.0 (`main` at `7cf166b` plus the benchmark harness) |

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

## Durable writes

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

## Next

Group commit, measured with this harness against these tables:

- **Throughput** should grow with the number of clients until the engine
  or the network is the limit, not the sync.
- **The `http` and `service` medians** should stop growing as
  4 ms × clients.
- **The per-client counts** should be even for `service` too, because a
  FIFO queue of writers cannot starve one.
- **The durability guarantee must not change.** A posting is acknowledged
  and visible to readers only after the sync that covers it. The SIGKILL
  test under load checks exactly that.

# Benchmarks

Run everything with one command:

```
bash bench/run_bench.sh          # full
bash bench/run_bench.sh quick    # ~5 seconds, noisier
```

It builds the library and the benchmarks, runs them, and writes a report
(with CPU model, core count and wait strategy) to `bench/results/`. A
latency number without those three things isn't a result.

| Program | Measures |
|---|---|
| `bench/bench_pingpong.c` | round trip between **separate processes**, N pairs, any payload size, spin or `sched_yield` polling |
| `bench/bench_py.py` | the same round trip with Python (ctypes) as the ping side |
| `bench/bench_threads.c` | N threads hammering one address: throughput and fairness (min/max wins per thread) |

One round trip is: ping `ADS_Send`, pong `ADS_Receive` + `ADS_Send`, ping
polls `ADS_Receive` until the reply lands, timed with `CLOCK_MONOTONIC`
after discarding warm-up. Every participant is a separate process doing a
real fresh `ADS_Attach` (the parent re-execs itself; it does not `fork()`
a copy that would share an in-memory region table).

## Reference run (this repo's test box)

Intel Xeon @ 2.30 GHz, **2 online CPUs**, Linux 6.18, gcc 13, full run:

| Case | p50 | p99 | max |
|---|---|---|---|
| 1 pair, 16 B, `sched_yield` | 2,210 ns | 3,563 ns | 89 µs |
| 1 pair, 16 B, busy-spin | 3,824 ns | 17,695 ns | 124 µs |
| 1 pair, 1,000 B (arena) | 2,777 ns | 4,297 ns | 91 µs |
| 8 pairs = 16 processes on 2 CPUs | 17,398 ns | 84,323 ns | 368 µs |
| Python (ctypes) <-> C, 16 B | 3,153 ns | 6,966 ns | 52 µs |

Threads on one address: 2 threads 2.1M ops/s (fairness 0.73), 8 threads
4.2M (0.72), 32 threads 5.0M (0.82).

Compared with `ADS_BENCHMARK_RESULTS.md` (1 core, `sched_yield`): the
published 2.1 µs median / 3.8 µs p99 is reproduced (2.2 / 3.6 µs). The
16-process case matches on median (published 18.2 µs, here 17.4 µs) and is
worse at p99 (42 µs published, 84 µs here); different hardware, so treat it
as the same order of magnitude, not a contradiction.

## Reading the numbers honestly

- **Spin beats yield only when every process has its own core.** Here the
  spinning pair is *slower* (3.8 µs vs 2.2 µs): two cores talking through
  cache-coherent memory pay for cross-core traffic that `sched_yield` on a
  shared core avoids. Don't read "spin" as "fast".
- `--wait auto` picks spin only when online CPUs >= 2 x pairs and prints
  what it chose.
- Shared VMs are noisy; run several times and compare medians. CI runs the
  benchmark as a smoke test and keeps the report, but does not gate on it.
- An older results document quoted a Java-binding figure (about 4 ms
  median); that was a property of the caller's polling loop, not of ADS, and is
  not reproduced here. No JNI benchmark is included.

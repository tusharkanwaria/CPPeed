# Benchmarks

`./build/cpeed_bench` prints this table. Machine: shared cloud VM, 2 vCPU Intel Xeon @ 2.3 GHz,
GCC 13, `-O3` (CMake Release), no core isolation or frequency pinning; the PMU is hidden, so
hardware counters print "n/a". Absolute numbers on a tuned box (isolated cores,
`performance` governor) will be lower and much steadier. The full NASDAQ-day replay, the
tick-to-trade loop and the optimisation log are in [LATENCY.md](LATENCY.md).

| Benchmark | Result | Notes |
|---|---|---|
| Order book add/cancel (L3, ~2k live orders) | 14.5 ns/op | hash table + flat price ladder + level bitmap, no allocation; counters n/a |
| ITCH 5.0 parse + full-market book, no prefetch | 82.8 ns/msg (12.1 M msgs/s) | synthetic day, 3 M messages, 2,000 symbols, 64 MB order table |
| ITCH 5.0 parse + full-market book, prefetch 8 ahead | 54.5 ns/msg (18.4 M msgs/s) | synthetic day, 3 M messages, 2,000 symbols, 64 MB order table |
| Engine: market data event -> decision | 46 ns/event | book update + strategy + risk + OMS (market maker) |
| Engine per event, distribution | p50 88, p90 206, p99 350, p99.9 488, p99.99 11703, max 25310 ns (n=316147) | fenced TSC per call; includes ~20 ns of timer cost |
| Binance depth JSON parse (20 levels) | 331 ns/msg | exact-layout single pass, SWAR decimals; general parser as fallback |
| Decimal string -> integer ticks | 5.5 ns | two 8-byte SWAR steps, no floating point |
| Binance message -> engine -> paper fill | 0.64 us/msg | 1568 k msgs/s per core: backtest speed |
| SPSC queue throughput (2 threads) | 327 M msgs/s | cached head/tail, 64-byte separated |
| SPSC round trip between threads | p50 579, p90 701, p99 884, p99.9 8290, p99.99 25356, max 1836841 ns (n=200000) | two cache-line transfers; includes timer cost |
| Seqlock store / load (32-byte top of book) | 1.7 / 1.5 ns | uncontended, same core |
| Broadcast ring publish (32-byte update) | 3.7 ns | producer never waits for readers |
| Async logger call (4 args incl. a string) | p50 84, p90 160, p99 290, p99.9 472, p99.99 13166, max 30925 ns (n=200000) | hot path only; formatting on another thread; 0 dropped |

Numbers from one run (30 Dec 2026), before the ITCH order table became direct-mapped
(31 Dec): for the real NASDAQ day with the current code, see
[LATENCY.md, section 8](LATENCY.md#8-the-real-nasdaq-day-order-references-a-direct-mapped-table-and-what-did-not-work). On this shared VM, results for the same binary vary
from run to run by 10-30% for the nanosecond rows and more for the two-thread rows (SPSC
throughput has ranged from 81 to 426 M msgs/s): its neighbours change. For before/after
comparisons of each hot-path component, run alternately on the same machine at the same
time, see [LATENCY.md, section 7](LATENCY.md#7-every-hot-path-component-before-and-after)
(`apps/cpeed_hotpath.cpp`, `scripts/compare_hotpath.py`, `scripts/count_instructions.sh`).

The p99.99 tails (10-30 µs) are the hypervisor and the scheduler: on this VM nothing is isolated.

## How each number is measured

- **Means** (`best_mean_ns`): time a loop of N operations, best of 5 repetitions. The best
  run is the one least disturbed by the scheduler, which is the right estimate of the code's
  own cost.
- **Distributions** time every call with fenced TSC reads (`sys/tsc.hpp`) into a
  log-linear histogram of raw ticks (`metrics.hpp`, ~6% resolution), converted to
  nanoseconds at report time. The ~18 ns cost of the fenced reads is included, so p50 here
  is higher than the mean above.
- **Engine input** is a 300,000-step simulator session (adds, cancels, executions across 4
  instruments) captured once and replayed into a fresh engine, so the strategy, risk checks
  and OMS all do real work.
- **SPSC round trip** bounces a value between two threads through two queues; it measures
  cross-core cache-line transfer, which on a VM depends on where the vCPUs land.

## What these numbers mean, and don't

- This is **in-process** time. Tick-to-trade on real hardware adds the NIC, PCIe, kernel
  (or kernel-bypass) stack and the wire, and is measured with NIC hardware timestamps or
  a network tap. The README's live numbers separate network latency from local processing.
- Over the internet, the engine is irrelevant to latency: Binance is ~70–100 ms from India
  and a few ms from AWS Tokyo. The engine's speed matters for backtest throughput (millions
  of events per second per core) and would matter in a colocated setup.
- JSON parsing (~1 µs) is the slowest step on the Binance path. Binance's binary SBE
  streams would remove most of it.

## Where the time went (optimisations that mattered)

- **O(1) order book clear** (generation counter instead of wiping a 2 MB table): the Binance
  adapter re-centres the book window often, and this made trade-file backtests 8× faster
  (16.7 s → 2.1 s for 1.2 M trades).
- **Backward-shift deletion** in the order table: no tombstones, so lookups stay short
  under heavy add/cancel churn.
- **Batch flag on multi-level updates**: the strategy runs once per Binance update instead
  of once per changed level.
- **Static strategy dispatch**: strategies are template parameters, so calls inline.

## Live run against Binance

49 minutes of BTCUSDT + ETHUSDT from a cloud VM, December 2026 (`cpeed_live`, 258,688
messages, one disconnect with automatic resync, 0 book errors, positions reconciled):

| Measurement | p50 | p99 |
|---|---:|---:|
| Network: Binance event time → received here (trades) | 86 ms | 111 ms |
| Decode + book sync per message (TLS, JSON, exact decimals) | 1.0 µs | 131 µs |
| Engine per event | 320 ns | 2.3 µs |

The network is ~100,000× the engine's time. Under live load the engine is slower than in the
microbenchmark because its caches are shared with TLS, JSON and the kernel on two vCPUs.

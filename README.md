<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/banner-dark.png">
  <img alt="CPPeed: low-latency trading system in C++20" src="docs/img/banner-light.png">
</picture>

# CPPeed

[![ci](https://github.com/tusharkanwaria/CPPeed/actions/workflows/ci.yml/badge.svg)](https://github.com/tusharkanwaria/CPPeed/actions/workflows/ci.yml)
[![itch-day](https://github.com/tusharkanwaria/CPPeed/actions/workflows/itch-day.yml/badge.svg)](https://github.com/tusharkanwaria/CPPeed/actions/workflows/itch-day.yml)

Project page: [tusharkanwaria.github.io/CPPeed](https://tusharkanwaria.github.io/CPPeed/)

A low-latency trading system in C++20. At its centre is a **NASDAQ TotalView-ITCH 5.0 feed
handler** that rebuilds the order book of every listed symbol from a real trading day, and a
**tick-to-trade loop**: ITCH over MoldUDP64 multicast with A/B line arbitration and
retransmission, full-market L3 books, a strategy, and OUCH 4.2 orders over SoupBinTCP,
measured from the kernel's receive timestamp to the order leaving the process. On the
other side, a **matching engine** (price-time priority, limit, market and IOC orders,
cancel and replace) that runs the venue: it takes OUCH orders, matches them with its
own order flow and publishes ITCH on the multicast lines.

Around it: a deterministic event-driven engine with an L3 book, OMS and pre-trade risk; a
Binance market-data adapter and order gateway written from the socket up; a paper exchange
with queue position; and a backtester that reproduces live sessions bit for bit. The
library, namespace and binaries use the short name `cpeed`.

| A full NASDAQ day ([workflow](.github/workflows/itch-day.yml), 30 Jan 2019) | |
|---|---|
| Messages / symbols | **368,366,634** / 8,713 |
| One core, parse + book update | **18.1 M messages/s**, 55 ns/message mean |
| Per message (timestamped individually) | p50 **49 ns**, p99 **249 ns**, p99.99 1.26 µs |
| Book integrity | 0 unknown order references, 0 book/order-table mismatches |
| Order table indexed by reference number instead of hashed ([why](docs/LATENCY.md#8-the-real-nasdaq-day-order-references-a-direct-mapped-table-and-what-did-not-work)) | 69.3 → 55.2 ns/message (−20%), identical final state |
| Software prefetch of the next messages' order slots and books | 88.2 → 56.0 ns/message (−36%) |
| 2 MB pages instead of 4 KB for the order table | 57.6 → 56.0 ns/message (−2.8%) |
| -O2 → -O3 -march=native + LTO + PGO | 54.9 → 52.8 ns/message (−4%) |

| Tick-to-trade on one host (loopback, 2-vCPU VM) | p50 | p99 |
|---|---|---|
| Kernel receive timestamp → order `send()` (spin mode) | 1.9 µs | 17 µs |
| Packet in user space → order `send()` (arbitration, ITCH, book, decision, OUCH) | ~450 ns | ~1.1 µs |
| Venue: ITCH packet out → OUCH order in (wire to wire on the host) | 6.2 µs | 43 µs |

| Matching engine ([docs/EXCHANGE.md](docs/EXCHANGE.md); GitHub runner, Intel Xeon 6973P-C) | |
|---|---|
| A fill / a cancel / a market order sweeping 16 orders, p50 | **19 ns** / 26 ns / 77 ns |
| Mixed session: 4 M commands on 16 books holding 65,536 orders | **12.8 M commands/s**; 4.0× a `std::map` + `std::deque` book on the same commands |
| Against a reference engine, every event and queue compared | 2,065,536 commands, **0 differences**; 5 of 5 planted bugs caught |
| Its ITCH output read back by the feed handler | 4.2 M messages, same books, 0 inconsistencies |

How each number is measured, what was optimised and what was not:
[docs/LATENCY.md](docs/LATENCY.md) and [docs/EXCHANGE.md](docs/EXCHANGE.md).

> **Real orders only on request.** `cpeed_trader` (Binance) defaults to paper trading.
> Testnet needs testnet keys; real money needs real keys, `--confirm-real-money` and an
> explicit `--max-position`. See [docs/TRADING.md](docs/TRADING.md).

## What's in it

| Area | Highlights |
|---|---|
| **ITCH 5.0 feed handler** | All 23 message types, zero-copy big-endian decoding, compile-time dispatch (a handler declares `on(const M&)` for what it needs; the rest is dead code). Full-market books: an order table indexed directly by reference number (16-byte slots on huge pages; a hash table on the side for orders that outlive their slot), books indexed by stock locate, price ladders with the best level at the back, two-stage software prefetch for the next messages. |
| **Market data transport** | MoldUDP64 framing; arbitration of any number of lines (first copy wins, early packets held, duplicates dropped); gaps that the other line does not fill within the arbitration delay are re-requested from the retransmission server; heartbeats reveal losses at the end of a burst. |
| **Order entry** | OUCH 4.2 (Enter, Cancel; Accepted, Executed, Canceled, Rejected, System Event) over SoupBinTCP 3.0 (login, sequenced/unsequenced data, heartbeats, incremental framing). |
| **Matching engine** | Price-time priority on many instruments, each with its own price grid; limit and market, day and IOC; partial fills; cancel in full or in part (keeps priority); replace. Orders in a pool of 32-byte nodes whose slot and generation are encoded in the order id (lookup = one index and one compare; stale ids rejected), each level an intrusive FIFO, a two-level bitmap for the next best price. Events go to a template sink; `ItchOut` publishes them as ITCH 5.0. |
| **Venue** | `cpeed_venue --exchange N`: the engine generates order flow while its own ITCH goes out on the A/B lines; client OUCH orders trade with it, rest and cancel, and appear on the feed. At the end the books rebuilt from the feed are compared with the engine's. Replay mode publishes a recorded day and fills IOC orders against its top of book. |
| **Hourly VWAP** | `cpeed_vwap FILE OUT.csv`: per symbol and hour, from the prints NASDAQ defines (E; printable C; P; Q crosses, optional), broken trades (B) taken back out, exact 128-bit sums. A `MarketBooks` listener hook that costs nothing when unused. |
| **Networking** | Multicast join, `recvmmsg` batches, `SO_TIMESTAMPING` (software and hardware) receive timestamps, `SO_BUSY_POLL`, an epoll loop without `std::function`, an io_uring receive path on raw system calls (`DEFER_TASKRUN`, optional `SQPOLL`), TCP with Nagle and delayed ACKs off. Also: own TLS + HTTP/1.1 + RFC 6455 WebSocket client for Binance. |
| **Inter-process** | Seqlock (one writer, wait-free readers, payload as relaxed atomic words: no data race) and a single-producer multi-consumer broadcast ring whose slow readers detect overruns instead of stalling the producer; both in POSIX shared memory. |
| **Logging** | Asynchronous binary logger: the hot path copies a format pointer, a TSC stamp and raw arguments into an SPSC ring (~25 ns); a background thread formats. Format/argument counts checked at compile time. |
| **Memory** | Explicit (hugetlbfs) or transparent huge pages with 2 MB alignment, pre-faulting, `mlockall`, verified through `/proc/self/smaps`. |
| **Measurement** | TSC clock (`lfence`/`rdtscp` fencing, invariant-TSC check, calibration against `CLOCK_MONOTONIC_RAW`), log-linear histograms in raw ticks with p99.99 and coordinated-omission correction, `perf_event_open` counters (IPC, cache/TLB/branch misses), and a machine report on every result. |
| **Engine** | Event → L3 book → strategy → pre-trade risk → OMS in one call chain: **~50 ns/event**. No allocation, locks or virtual calls (strategies are template parameters); PnL kept incrementally; quotes reused while the top of the book is unchanged. |
| **Order book** | L3 with a flat price ladder, a bitmap of non-empty levels (next best price in a few word reads), 16-byte order slots, a `top_version` for cheap change detection. |
| **Binance gateway** | Signed REST (HMAC-SHA256), exchange filters, idempotent client order ids, crash recovery from an atomically written state file, unknown-status (`-1007`) resolution, rate limits, balance reconciliation, loss limits. |
| **Paper exchange** | Fees, order latency, **queue-position model**, depth-walking taker fills, cancel/fill races. |
| **Backtesting** | Recorded L2 sessions, historical trades and klines; parallel grids; walk-forward and hold-out evaluation; fill markouts. |
| **Correctness** | ITCH books checked against a reference model and on a full day; the matching engine against a reference engine on random, fuzzed and battle-test command streams, its ITCH output replayed into the feed handler; libFuzzer targets for every wire parser (ITCH, MoldUDP64, SoupBinTCP/OUCH, Binance JSON), the trading engine and the matching engine, with invariant and differential checks; MoldUDP64 recovery under loss, reordering and duplication; end-to-end tests over loopback in all three receive modes; GCC and Clang, ASan/UBSan and TSan, clang-tidy in CI; bit-exact replay of live sessions. |

## Quick start

Linux, CMake ≥ 3.20, GCC 12+ or Clang 15+, OpenSSL and zlib dev headers
(`sudo apt install libssl-dev zlib1g-dev`). NASDAQ's sample ITCH days are at
`https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/` (about 5 GB each, compressed).
Python 3 (standard library only) runs the integration tests against fake exchanges.

```bash
cmake -B build && cmake --build build -j && ctest --test-dir build

./build/cpeed_itch --synthetic 20000000 --repeat 3  # ITCH handler on a synthetic day
./build/cpeed_itch 01302019.NASDAQ_ITCH50.gz --top AAPL,MSFT --until 12:00:00
./build/cpeed_exchange                              # matching engine benchmarks
./build/cpeed_exchange --check 500000               # against the reference engine
./build/cpeed_vwap 01302019.NASDAQ_ITCH50.gz vwap.csv          # hourly VWAP per symbol
./build/cpeed_venue --exchange 200000 &             # an exchange: matching engine behind OUCH
./build/cpeed_venue --synthetic 500000 --loss-a 0.02 --loss-b 0.02 &   # or: replay a day
./build/cpeed_t2t --mode spin --shm /cpeed_md &     # trading client: ITCH in, OUCH out
./build/cpeed_md_reader /cpeed_md                   # another process reading the books
./build/cpeed_sim                                   # everything simulated
./build/cpeed_bench                                 # microbenchmarks
./build/cpeed_live --duration 600 --record btc.rec  # live Binance data, paper fills
./build/cpeed_backtest --recording btc.rec          # replays it exactly
./build/cpeed_trader                                # trend filter on live BTC prices, paper fills
```

Backtests on free historical data:

```bash
K=$(scripts/fetch_binance_klines.sh BTCUSDT 2023-01 2026-11 15m)   # downloads, prints --klines args
./build/cpeed_backtest $K --capital 1000 --quote-value 200 --max-position 100000 \
    --strategy trend --param fast_s=86400 --param slow_s=604800,1209600 --walk-forward 4
```

`--help` on any program lists every option; strategies and their parameters are listed there too.

## Programs

| Program | Purpose |
|---|---|
| `cpeed_itch` | ITCH 5.0 feed handler benchmark: a NASDAQ day file (raw, `.gz` or stdin) or a synthetic day → full-market books; throughput, latency per message type, counters, integrity checks, a digest of the final state, books at `--until HH:MM:SS`. `--table direct\|hash`, `--orders N`, `--prefetch K`, `--pages`, `--core`, `--lock`. |
| `cpeed_exchange` | Matching engine benchmarks (add and cancel, one fill, cancel, replace, a 16-order sweep), a mixed multi-instrument session with and without ITCH publishing against the textbook `std::map` design, `--check N` (battle test against the reference engine), `--session FILE` (the session's ITCH). |
| `cpeed_vwap` | Hourly and running VWAP per symbol from an ITCH day (raw, `.gz` or stdin) to CSV; broken trades removed; `--no-cross`. |
| `itch_refs` | How order references behave on a real day (runs, ages) and what a direct-mapped order table would do with them. |
| `cpeed_venue` | NASDAQ-style venue: publishes ITCH as MoldUDP64 on A/B multicast lines (`--loss-a/b` to drop packets), serves retransmissions, accepts OUCH over SoupBinTCP; measures wire-to-wire tick-to-trade. `--exchange N` runs the matching engine (its own order flow, client orders matched with it); `--itch`/`--synthetic` replays a day. |
| `cpeed_t2t` | Trading client: A/B arbitration, books, a taker rule, OUCH orders; `--mode` spin, epoll or uring; wake-up, tick-to-trade, in-process and round-trip latencies; `--shm` publishes book updates; `--log` uses the async logger. |
| `cpeed_md_reader` | Second process reading the shared-memory book updates; cross-process latency. |
| `cpeed_sim` | Whole stack against a simulated matching engine: binary feed on lossy A/B lines, order-entry protocol, drop copy, journal. `--threaded --core N` runs the engine on its own pinned thread with SPSC queues. |
| `cpeed_live` | Engine on live Binance spot data with the paper exchange. `--strategy`, `--latency-ms`, fees, `--record` (raw session), `--journal` (engine inputs). |
| `cpeed_backtest` | Same engine over `--recording` files, `--trades` or `--klines` CSVs. Grids run in parallel; `--walk-forward K` and `--split F` keep results out of sample; `--equity-csv`, `--results-csv`. |
| `cpeed_trader` | Runs a slow strategy on live Binance candles and keeps a position in line with it: `--mode paper` (default), `testnet` or `live`; or holds the weights of an external target-weights file (`--targets`); trade journal, Telegram alerts. `scripts/run_portfolio.sh` runs it across coins, `scripts/trader_report.py` turns the journals into FIFO gains by financial year. Runbook: [docs/TRADING.md](docs/TRADING.md). |
| `cpeed_bench` | Microbenchmarks; prints a Markdown table. |

## Architecture

```
            live: Binance WebSocket + REST           backtest: recording / trades CSV
                         │                                       │
                         ▼                                       ▼
            binance::Driver (parse, BookSync, window)    backtest::TradeTape
                         └──────────────┬────────────────────────┘
                                        ▼   InputEvent (56 bytes, trivially copyable)
   ┌──────────────────── Pipeline: one clock = exchange event time ─────────────────────┐
   │  BasicEngine<Strategy>:  OrderBook → Strategy → PreTradeRisk → OrderManager        │
   │        ▲ fills / acks                                    │ OrderRequest            │
   │        └──────────── PaperExchange (latency, queue, fees) ◄┘                        │
   └────────────────────────────────────────────────────────────────────────────────────┘
        │ every input event                 │ fills, mids              │ order stream
        ▼                                   ▼                          ▼
   JournalWriter (SPSC → thread)     PerformanceTracker          OrderHash (replay check)
```

The simulator (`cpeed_sim`) uses the same engine with its own binary feed handler, wire
protocols and matching engine.

The NASDAQ path:

```
 cpeed_venue                                      cpeed_t2t (one pinned thread)
 ITCH day ─► MoldUDP64 ─┬─ line A, multicast ───►─┐  recvmmsg spin / epoll / io_uring
                        └─ line B, multicast ───►─┤  kernel rx timestamps
 retransmission server ◄─ request (gap) ──────────┤  MoldUDP64 arbitration (A/B, re-request)
                       ─► missing messages ─────►─┘  ITCH 5.0 dispatch ─► MarketBooks (every symbol)
                                                        │ top of book changed
 OUCH 4.2 / SoupBinTCP ◄─── Enter Order (IOC) ─────── strategy ──► shared memory ─► cpeed_md_reader
   fill vs. its own book ──► Accepted / Executed / Canceled ─►      (seqlock table + broadcast ring)
```

Details and the reasoning behind each choice: [docs/DESIGN.md](docs/DESIGN.md).

## Performance

Shared 2-vCPU cloud VM unless stated (noisy; no isolated cores; hardware counters hidden).
Method and full tables: [docs/LATENCY.md](docs/LATENCY.md) and [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

| Benchmark | Result |
|---|---|
| ITCH full NASDAQ day, one core (GitHub runner, AMD EPYC 7763) | 18.1 M msgs/s (14.3 M before the direct-mapped order table); p50 49 ns, p99 249 ns per message |
| ITCH synthetic day (VM) | 53 ns/msg with two-stage prefetch (62 before), 86 without |
| Engine, market data event → decision (mean) | 53 ns (68 before) |
| Order book add/cancel, dense / sparse book | 15 / 24 ns (16 / 74 before) |
| Pre-trade risk check; OMS operation; order encode | 6.8 ns; ~2 ns; 5.2 ns |
| Binance depth update, 20 levels: JSON to integers | 374 ns (1,363 before) |
| Binance message → book sync → engine → paper fill | 0.68 µs (1.59 before) |
| Tick-to-trade, kernel rx → order send() | p50 1.9 µs spin, 12.8 µs epoll |
| Seqlock store / load; broadcast ring publish | 1.5 / 1.4 ns; 2.9 ns |
| Async logger call | p50 ~25 ns after timer cost |
| SPSC queue | 400 M msgs/s; round trip between threads p50 ~470 ns |

"Before" is the same benchmark on the previous version, run alternately on the same
machine; every change is checked to give identical decisions (docs/LATENCY.md, section 7).

Over the internet the engine is not the bottleneck: from India, Binance (AWS Tokyo) is
~70–100 ms away. The NASDAQ path exists to show what the same code does where
microseconds matter.

## Testing

- ITCH: every message type round-trips; full-market books match a reference model on
  synthetic days fed in random-sized chunks; a full NASDAQ day shows 0 unknown references
  and 0 book/order-table mismatches (`tests/test_itch.cpp`, `itch-day` workflow).
- MoldUDP64 arbitration under 8% loss per line, reordering and duplication, with the
  retransmission server filling double losses: every message exactly once, in order.
- `tests/t2t_integration.py`: venue, trading client and shared-memory reader over
  loopback, with loss on both lines, in spin, epoll and io_uring modes.
- Seqlock and broadcast ring under concurrent readers (threads and a forked process), the
  async logger, UDP/epoll/io_uring/TCP sockets, huge-page buffers (`tests/test_lowlatency.cpp`).
- Fuzzing (`fuzz/`): libFuzzer + ASan/UBSan on the ITCH handler (book invariant, and the
  direct-mapped order table against the hash table on every input), MoldUDP64,
  SoupBinTCP/OUCH, Binance JSON (against the replaced parser), and the whole trading engine
  on arbitrary event streams (incremental PnL against a full recomputation); one minute
  each in CI. The full NASDAQ day also runs clean under ASan/UBSan.
- Equivalence (`tests/test_equivalence.cpp`): the optimised parsers, risk check, feed
  handler, ITCH order table and price ladder against the code they replaced, kept in the
  library or verbatim in `tests/reference/`, on millions of random, mutated and edge-case
  inputs; `scripts/same_decisions.sh` checks whole-system decisions (order hashes, PnL)
  against any earlier commit; `cpeed_itch` prints a digest of the final books and orders,
  identical on the full day for every speed-only change.
- Performance A/B (`itch-ab` workflow): two git refs built and run alternately on a real
  NASDAQ day on a CI runner, min and median of several rounds, plus the state digest.
- CI: GCC and Clang, release, ASan/UBSan and TSan builds, clang-tidy.
- Unit and model-based tests for the book, the feed synchronisation, the OMS, risk, the paper
  exchange and the backtester (`tests/*.cpp`), run under ASan/UBSan and TSan in CI.
- Live/backtest equivalence: a recorded session replays to the same order hash and PnL.
- `tests/live_integration.py` runs `cpeed_live` against a fake Binance market-data server
  that injects stale snapshots, lost updates, fragmented frames and dropped connections.
- `tests/trader_integration.py` runs `cpeed_trader` against a fake Binance REST API that
  checks signatures, filters and balances and injects rate limits, unknown order status,
  partial fills and crashes mid-order.

## Documentation

- [docs/LATENCY.md](docs/LATENCY.md): measurement method, the full-day replay, the optimisation log, network modes, machine tuning
- [docs/DESIGN.md](docs/DESIGN.md): architecture, hot path, determinism, the paper exchange model, testing
- [docs/TRADING.md](docs/TRADING.md): running the trader on paper, testnet and live; safety rails; how it is tested
- [docs/BENCHMARKS.md](docs/BENCHMARKS.md): numbers and how they were measured
- [docs/INTERVIEW.md](docs/INTERVIEW.md): talking points and likely questions

## Limitations

- No kernel bypass (AF_XDP, DPDK, ef_vi): it needs a NIC that supports it; on loopback or a
  VM it would be slower than sockets. Receive is isolated in `net/` for when it is added.
- Latencies are from cloud VMs with no isolated cores; hardware timestamps need a NIC that
  provides them (the code asks for them).
- `cpeed_venue` fills IOC orders against the published book but does not publish those
  fills, and implements the OUCH messages the client uses (no replace).
- One working order per side per instrument; no replace messages (cancel + new).
- No historical spot order book exists for free, so `--trades` and `--klines` backtests use a
  synthetic book. Queue-sensitive strategies need recorded sessions (`cpeed_live --record`).
  Candles are replayed open → close only, which avoids look-ahead but hides intrabar moves.
- Positions open at the end of a backtest window are marked to mid, not liquidated.
- `cpeed_trader` is for slow strategies (REST polling, IOC orders, one symbol per process).
  Quoting strategies would need the WebSocket user-data stream and order amendments.

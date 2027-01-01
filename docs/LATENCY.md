# Latency: how it is measured, what was optimised, what it costs

This is the working log for the latency-critical paths: the NASDAQ ITCH feed handler, the
market data transport, order entry and the inter-process plumbing. Every number here comes
from a program in this repository and says which machine it ran on. Cloud machines are
noisy (shared hosts, no isolated cores, hardware counters hidden by the hypervisor), so
treat absolute numbers as upper bounds and the comparisons as the point.

## 1. Measuring

**Clock.** `sys/tsc.hpp` reads the time-stamp counter (`rdtsc`, ~7–25 cycles, no system
call). A timed region starts with `lfence; rdtsc; lfence` and ends with `rdtscp; lfence`, so
instructions cannot leak into or out of it. The counter must be *invariant* (constant rate,
running in deep C-states: `constant_tsc` and `nonstop_tsc` in `/proc/cpuinfo`, which every
program checks and prints). It is calibrated against `CLOCK_MONOTONIC_RAW`, not the
NTP-slewed clock. Histograms record raw ticks; conversion to nanoseconds happens only when
reporting, so the hot path never divides.

**One read per message.** The ITCH benchmark timestamps every one of 368 M messages. Two
fenced reads per message would cost more than many messages. Instead it reads the TSC once
per message, unfenced, and records the difference from the previous read: each sample is
one message's cost plus one counter read (0.4 ns on the AMD runner, ~10 ns on the Intel VM;
printed with the results).

**Distributions, not averages.** `LatencyHistogram` (`metrics.hpp`) is log-linear: 16
sub-buckets per power of two (~6% resolution), fixed 7.8 KB, O(1) record. Reports give
p50/p90/p99/p99.9/p99.99/max and the sample count.

**Coordinated omission.** A loop that sends a request, waits for the answer, then sends the
next never measures the requests that *would* have been sent during a stall. For
fixed-rate measurements, `record_corrected(value, interval)` back-fills those samples, as
HdrHistogram does. The venue publishes at a fixed rate on its own clock, so a slow client
shows up as queueing in its wake-up numbers rather than being hidden.

**Hardware counters.** `sys/perf.hpp` opens cycles, instructions, LLC misses, branch misses,
L1d and dTLB load misses for the calling thread with `perf_event_open`. Both machines used
here hide the PMU (Firecracker VM, Azure VM), so the programs print "counters n/a" there;
on a laptop or bare metal they print IPC and misses per message.

**Machine report.** Every benchmark prints the CPU, kernel, isolated and `nohz_full`
cores, frequency governor and transparent-huge-page setting it ran with.

## 2. A full NASDAQ trading day

`.github/workflows/itch-day.yml` downloads NASDAQ's public TotalView-ITCH 5.0 sample for
30 January 2019 (4.8 GB compressed, 11.2 GB raw) and streams it through `cpeed_itch`:
`gzip -dc` runs in another process, the handler is pinned to its own core, the order table
sits on 2 MB huge pages, and memory is locked. (Run of 31 Dec 2026, with the direct-mapped
order table and SIMD ladder of section 8.)

| | |
|---|---|
| Messages | 368,366,634 (A 163.0 M, D 158.3 M, U 27.2 M, E 8.1 M, X 4.7 M, I 3.7 M, F 1.7 M, P 1.3 M, ...) |
| Symbols | 8,713 |
| Throughput, one core | **18.1 M messages/s**, 55.2 ns/message mean, I/O and decompression excluded (14.3 M, 70.2 ns before section 8) |
| Per message (with a timestamp on every message: 15.2 M messages/s) | p50 **49 ns**, p90 98 ns, p99 **249 ns**, p99.9 471 ns, p99.99 1.26 µs (before: 345 ns at p99, 1.6 µs at p99.99) |
| Peak live orders | 1,742,866 (order table: 16.7 M slots, 256 MB, plus a 64 MB side table that peaked at 1.42 M orders; never rehashed) |
| Integrity | 0 unknown order references, 0 duplicate references, 0 over-executions, **0 book/order-table mismatches**; state digest `fe7f01325acfb7f4` |
| Machine | GitHub Actions runner: AMD EPYC 7763, 4 vCPUs, shared host |

Per message type (ns):

| Message | Share | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| add (A/F) | 44.7% | 49 | 79 | 177 | 379 |
| delete (D) | 43.0% | 49 | 88 | 209 | 445 |
| replace (U) | 7.4% | 98 | 236 | 419 | 654 |
| execute (E/C) | 2.2% | 49 | 59 | 170 | 327 |
| cancel (X) | 1.3% | 49 | 59 | 150 | 353 |

Replace is the expensive one: it is a delete and an add of a different reference number,
so two order-table lookups and two ladder updates.

**How we know the books are right.** On a complete day every execute, cancel, delete and
replace refers to an order the handler has seen, so any parsing or bookkeeping slip shows up
as an unknown reference: there are none in 368 M messages. Each ladder level is checked
against the order table on every update (a mismatch would be counted; there are none). The
end-of-day state is empty (NASDAQ deletes every resting order), and the prices make sense:
AAPL, which reported earnings the evening before and rose about 7% that day, trades at a
VWAP of $163.56 with a last print of $165.55; MSFT and TSLA, which reported after that
day's close, show last prints (after hours) below their VWAPs. The book was left crossed
after 102 of 175 M top-of-book changes; the handler counts these by hour and does not
"repair" them, because the feed is the authority (crossed interest can be displayed around
auctions and halts).

The same handler is tested against a reference model (maps everywhere, no cleverness) on
synthetic days fed in random-sized chunks (`tests/test_itch.cpp`), and fuzzed with an
invariant check: whatever bytes arrive, every price level must equal the sum of its orders
(`fuzz/fuzz_itch.cpp`).

## 3. Optimisation log

Each entry: what was measured, what changed, what it bought. Synthetic numbers are from a
2-vCPU Intel Xeon VM (`cpeed_itch --synthetic`, 5 M messages, 2,000 symbols); full-day
numbers from the workflow above.

### Software prefetch of the next messages' order slots

*Observation.* Executes, cancels, deletes and replaces carry only an order reference; the
handler must find the order in a table of up to 1.7 M live orders (64 MB): almost always a
cache miss, and the CPU cannot start it early because the address depends on the message.
The feed, though, is already in memory: the reference of message n+K is readable while
message n is processed.

*Change.* The replay loop keeps a second cursor K messages ahead and issues
`__builtin_prefetch` for the slot that message will probe (`cpeed_itch --prefetch K`).

| Prefetch distance | 0 | 1 | 2 | 4 | 8 | 16 |
|---|---|---|---|---|---|---|
| Synthetic, ns/message | 97.0 | 79.1 | 66.4 | 60.0 | 56.3 | 56.7 |

Full day: **106.9 → 70.2 ns/message (−34%)** with K = 8 (2 MB pages, no per-message
timing; table below). Eight messages ahead covers a memory latency of ~80–100 ns at
~50–70 ns per message; further ahead buys nothing.

### Order table layout

(The hash table described here is now the side table of a direct-mapped one, which is
23-25% faster on the real day: section 8.)

- **16-byte slots.** Reference number (47 bits), side (1 bit) and stock locate (16 bits)
  share one 64-bit key; with price and open shares that is 16 bytes, four slots per cache
  line. Linear probing then usually finds a key in the line it already loaded.
- **Backward-shift deletion** instead of tombstones: 158 M deletes a day would otherwise
  fill the table with dead slots and lengthen every probe.
- **Load factor ≤ 0.5**, sized up front (`--orders`); growth exists but is off the fast path
  (`[[gnu::noinline]]`) and counted. The real day never grew.
- **Table size against the cache.** Synthetic, 274 K live orders: 16 MB table 51.4 ns, 128
  MB table 60.0 ns per message. The default (4 M slots, 64 MB) is the smallest that holds a
  real day's 1.74 M peak at half load.

### Books indexed by stock locate

Every ITCH message header carries a 16-bit stock locate code assigned in the morning's
stock directory. Books live in an array indexed by it: no symbol hashing or string
comparison per message.

### Price levels: sorted vector, best at the back

Each side is a vector of levels sorted so the best price is last. Nearly all activity is at
or near the touch, so `lower()` scans at most 8 levels from the back before falling back to
binary search, and inserting or erasing near the back moves a few bytes. A flat array
indexed by price (what the crypto engine's `OrderBook` uses) does not fit ITCH: prices span
$0.0001 to $199,999.9999 and some symbols have orders far from the touch.

### Huge pages

The order table is allocated with `MAP_HUGETLB` when 2 MB pages are reserved
(`--reserve-hugepages`), else with `madvise(MADV_HUGEPAGE)` on a 2 MB-aligned range
(transparent huge pages), else 4 KB pages; `huge_bytes()` reads `/proc/self/smaps` to
report what the kernel actually provided. A 64 MB table is 16,384 4 KB pages, far more than
the L2 TLB holds, so random probes also miss the TLB; with 2 MB pages it is 32 entries.

| Order table pages | Synthetic | Full day, prefetch 8 | Full day, no prefetch |
|---|---|---|---|
| 4 KB | 63.2 ns/message | 75.9 ns/message | 116.2 ns/message |
| 2 MB | 58.8 (THP) | **70.2** (hugetlbfs) | 106.9 (hugetlbfs) |

Huge pages are worth ~8% whether or not the misses are prefetched: prefetching hides the
cache miss but the page walk for a 64 MB table spread over 16,384 small pages is still
there.

### Compiler options

`scripts/compare_builds.sh` builds the handler five ways and replays the same input
(PGO is trained on a *different* synthetic day so the profile is not fitted to the test):

| Build | Synthetic (2-vCPU Intel VM) | Full day (AMD EPYC runner) |
|---|---|---|
| -O2 | 59.4 | 80.6 |
| -O3 | 55.7 | 77.9 |
| -O3 -march=native | 59.9 | 76.1 |
| + LTO | 56.1 | 73.7 |
| + PGO | **51.9** | **72.3** |

(ns/message; the full-day column was measured with prefetch 4 and transparent huge pages, so it is not
comparable with the tables above.) On the full day each step helps a little and the total
is −10%; on the noisy VM only PGO stands out of the run-to-run noise. PGO lays out the
message-type switch and the probe loops by observed frequency; it is trained on a
synthetic day, not the measured one.

## 4. The network path

`cpeed_venue` publishes ITCH in MoldUDP64 on two multicast groups (lines A and B) on
loopback; `cpeed_t2t` receives both, arbitrates, rebuilds the books and, when a simple taker
rule fires, sends an OUCH 4.2 IOC order over SoupBinTCP. The venue puts the sequence
number of the triggering ITCH message in the order token, so it can measure wire to wire.

Three latencies are reported, all from software timestamps:

- **wake-up**: kernel receive timestamp of the datagram (`SO_TIMESTAMPING`) → the packet in
  user space;
- **tick-to-trade in process**: kernel receive timestamp of the triggering packet → the
  order's `send()` call;
- **wire to wire on the host**: the venue's TSC when the ITCH packet left it → its TSC when
  the order arrived (two trips through the loopback stack and both processes' loops).

Receive modes compared (`scripts/net_modes.sh`, 200 K messages at 100 K messages/s, venue
and client pinned to the VM's two vCPUs):

| Receive mode | Wake-up p50 / p99 (µs) | Tick-to-trade p50 / p99 (µs) | Wire to wire p50 / p99 (µs) | CPU when idle |
|---|---|---|---|---|
| spin: non-blocking `recvmmsg` on each socket | **1.6 / 8.7** | **1.9 / 17.4** | **6.2 / 42.7** | one core at 100% |
| epoll: sleep in `epoll_wait` | 11.8 / 19.5 | 12.8 / 20.5 | 16.9 / 25.8 | ~0 |
| io_uring: receives in flight, completions polled | 15.4 / 31.7 | 7.4 / 21.5 | 13.8 / 32.1 | one core at 100% |

What this shows:

- **Sleeping costs ~10 µs.** epoll's wake-up is the scheduler switching the thread back in;
  spinning removes it at the price of a core. Production feed handlers spin.
- **io_uring is not automatically faster.** With default setup, completions for receives
  are posted by task work that interrupts the thread: wake-up p50 was 31.7 µs. Setting
  `IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN` (completions produced when the
  polling thread asks, `net/uring.hpp`) halved it to 15.4 µs, still behind plain
  `recvmmsg` spinning. io_uring pays off for many sockets, large batches or zero-syscall
  operation with `SQPOLL` (an extra kernel thread, i.e. another core); for one or two hot
  multicast sockets a spin loop is simpler and faster.
- **In-process work is a small part.** From a packet in hand to the order on the socket
  (MoldUDP64 arbitration, ITCH decode, book update, decision, OUCH encode) is p50 ~450 ns;
  the rest of tick-to-trade is the kernel. That is why trading firms bypass it.

A/B arbitration and recovery are exercised in every run: the integration test drops 4% of
packets on each line independently, so ~0.16% of packets are lost on both and must be
re-requested; every message still arrives exactly once and in order
(`tests/t2t_integration.py`, in all three modes).

### Inter-process and logging costs (`cpeed_bench`)

| Operation | Cost |
|---|---|
| Seqlock store / load, 32-byte top of book | 1.5 / 1.4 ns uncontended |
| Broadcast ring publish, 32-byte update | 2.9 ns |
| Async logger call, 4 arguments incl. a string | p50 43 ns, p99 188 ns (incl. ~18 ns timer cost) |
| Shared memory, publish → read in another process | p50 ~2.3 µs on the shared 2-vCPU VM (three busy processes on two cores); a few hundred ns with a core per process |

## 5. Tuning a machine for these numbers

None of this was possible on the cloud VMs used above; it is what to do on a real box.

```bash
# Kernel command line: keep cores 2-3 for the hot threads only
isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 irqaffinity=0,1 intel_idle.max_cstate=1 processor.max_cstate=1

sudo cpupower frequency-set -g performance        # no frequency ramp-up on a burst
echo 256 | sudo tee /proc/sys/vm/nr_hugepages      # 512 MB of 2 MB pages
sudo ethtool -C eth0 rx-usecs 0 rx-frames 1        # no interrupt coalescing
sudo ethtool -G eth0 rx 4096                       # deeper NIC ring: absorb bursts
sudo sysctl net.core.busy_poll=50 net.core.busy_read=50 net.core.rmem_max=67108864
sudo ethtool -T eth0                               # does the NIC timestamp in hardware?

# Run: venue elsewhere; handler on an isolated core, memory locked, FIFO priority
sudo ./build/cpeed_t2t --mode spin --core 2 --busy-poll 50 --lock
sudo ./build/cpeed_itch day.gz --core 3 --reserve-hugepages 64 --lock
```

`SO_TIMESTAMPING` already asks for hardware receive timestamps; on a NIC that provides
them, wake-up and tick-to-trade can be measured from the wire instead of from the kernel.

## 6. Not done, and why

- **Kernel bypass (AF_XDP, DPDK, Solarflare ef_vi / Onload, Exablaze).** This is where the
  remaining microseconds are, but it needs a NIC with a driver for it. On loopback or in a
  VM, AF_XDP runs in generic (copy) mode and is slower than the socket path above, so a
  number from it would mislead. The structure here is ready for it: receive is isolated in
  `net/` behind "give me datagrams with timestamps", and everything after the datagram is
  unchanged. The design would be: an XDP program steering the feed's UDP port to an
  `AF_XDP` socket in zero-copy mode, a UMEM of 2 KB frames on huge pages, the fill ring
  refilled from the same core, and the handler parsing MoldUDP64 straight out of UMEM.
- **Hardware counters on the published numbers**: hidden by both hypervisors; run
  `cpeed_itch` on bare metal to get IPC and misses per message.
- **FPGA or NIC-side parsing**: out of scope for a software project.

## 7. Every hot-path component, before and after

A pass over each component on the path from bytes in to order out: the feed handlers,
the order book, the OMS and order encoding, pre-trade risk and the engine that ties them
together. Each change had to pass three checks before it stayed:

- **It is faster on two measures.** `cpeed_hotpath` runs one fixed workload per
  component; `scripts/compare_hotpath.py` runs the old and new builds alternately, seven
  times each, and reports the median (so both see the same host noise).
  `scripts/count_instructions.sh` counts instructions per operation with Callgrind around
  the measured loop only, which is deterministic where timing is not.
- **It gives the same answers.** The code it replaced is kept verbatim in
  `tests/reference/*_v1.hpp`; `tests/test_equivalence.cpp` compares old and new on
  millions of random, mutated and edge-case inputs, and `fuzz/fuzz_binance_json.cpp` does
  the same under libFuzzer.
- **The system decides the same.** `scripts/same_decisions.sh` builds `tools/decisions.cpp`
  against the old and new trees: order hashes, PnL and counters from five full simulated
  sessions, all five strategies through the Binance adapter, and full-market ITCH books
  must be identical. They are.

Results (2-vCPU Intel Xeon VM, GCC 13 -O3, median of 7 alternating runs; p99 includes
~20 ns of timer cost; instructions from Callgrind):

| Component | Before: mean, p99 | After: mean, p99 | Instructions before → after |
|---|---|---|---|
| Binance depth JSON, 20 levels | 1,363 ns, 1,524 ns | **374 ns**, 427 ns | 22,857 → 6,992 |
| Binance trade JSON | 162 ns, 229 ns | **53 ns**, 103 ns | 3,546 → 1,153 |
| Decimal string to integer ("97123.45000000") | 17.4 ns | **7.0 ns** | 310 → 133 |
| Binary feed: decode + A/B arbitration (per packet) | 3.3 ns, 65 ns | **2.1 ns**, 21 ns | 49 → 31 |
| ITCH 5.0 into full-market books (synthetic day) | 63.5 ns, 350 ns | **56.1 ns**, 305 ns | 228 → 268 |
| Order book add/cancel, ~2k orders near the touch | 16.5 ns, 183 ns | **15.4 ns**, 145 ns | 76 → 89 |
| Order book, sparse (best level empties, next far away) | 74.3 ns, 350 ns | **23.7 ns**, 137 ns | 500 → 109 |
| OMS: open + ack + fill or cancel (one order's life) | 7.3 ns | 7.3 ns | 121 → 121 |
| Order encode: OUCH Enter Order in its SoupBinTCP frame | 9.5 ns | **5.2 ns** | |
| Pre-trade risk check | 8.3 ns, 61 ns | **6.8 ns**, 69 ns | 40 → 98 |
| Engine: market data event → decision | 68.5 ns, 427 ns | **53.2 ns**, 366 ns | 533 → 462 |
| Binance message → book sync → engine → paper fill | 1,591 ns, 2,194 ns | **683 ns**, 1,097 ns | 18,108 → 6,830 |

### Feed handlers

**Binance JSON: 3.6× (depth), 3.1× (trade).** The general pull parser checked bounds and
whitespace at every character, walked the payload twice (once to find where the
combined-stream envelope's `data` ends, once to parse it) and converted numbers digit by
digit. Now:

- *Exact-layout parsers.* Binance sends each message type with the same keys in the same
  order and no whitespace, so `parse_depth_update_exact` / `parse_trade_exact` match that
  layout in one pass of literal compares. Anything else (a new field, whitespace, other
  key order, any malformed input) returns "not this layout" before touching state and the
  general parser decides, so every input gets the answer it always got.
- *The envelope is not skipped any more.* `Driver::fast_message` takes the payload as
  everything between `"data":` and the final `}` and confirms it by parsing it exactly to
  its end; otherwise the original path runs.
- *Numbers with SWAR.* Binance prints every price and quantity as digits, a dot and eight
  decimals. One 8-byte load finds the dot (the first non-digit byte, found with a
  bit trick and `tzcnt`) and holds the integer digits; a second holds the decimals; each
  becomes a number with three multiplies. Closing quotes are found eight bytes at a time.
- *No divide per number.* Converting to ticks and lots divided by the tick and step
  sizes (twice: `%` and `/`), and a 64-bit divide is ~25-40 cycles. `ExactDivider`
  precomputes ⌈2⁶⁴/d⌉ once per symbol; the quotient is the high half of one multiply, off
  by at most one, fixed with one multiply-compare.
- *Found on the way:* the original decimal parser computed `whole * 1e8 + frac` in signed
  64-bit and overflowed (undefined behaviour) for 92233720368.54775808 and above. The
  differential test caught it the first time it ran; the new parser rejects those values.

**Binary feed: 1.6×.** The sequence number is read straight from the wire before the
message is decoded: with two lines, half of all packets are the losing copy and are now
dropped after one 8-byte load. An in-order packet is delivered directly instead of being
copied into the reorder window and read back.

**ITCH: −12% (−14% in `cpeed_itch`).** The prefetch now covers everything a message will
touch, in two stages: eight messages ahead, the order slot (both slots for a replace, whose
new reference is a second random probe) and the book; two messages ahead, when the book
itself is in cache, the best level of each side. One finding worth knowing: the first
version made things slower (62 → 93 ns). GCC saw a function whose only effect was a
prefetch, classed it as pure, and deleted every call to it: there were no prefetch
instructions left in the binary. The prefetch helpers are now `[[gnu::always_inline]]`,
and `objdump | grep prefetch` is part of checking the build. A second trap of the same
kind, found while adding the VWAP listener: instantiating `MarketBooks` with a second
listener in the same program changed what GCC inlined into the first (+10 instructions
per message, no change in the source of the path that ran); instruction counts with
callgrind before and after are now part of changing the book
([EXCHANGE.md, section 6](EXCHANGE.md#6-hourly-vwap-from-itch)).

On the real NASDAQ day (30 Jan 2019, 368 M messages, GitHub runner with an AMD EPYC 7763)
the gain was smaller: 70.2 → 68.6 ns/msg (14.3 → 14.6 M msgs/s), about the size of the
difference between two runners. What did move the real day was the order table: section 8.

### Order book

**Sparse books 3.1×, dense 7%.** When the best level emptied, the next best was found by
walking the price ladder one level at a time; in a thin book that is hundreds of loads
(max 1 ms in the old run). A bitmap of non-empty levels per side (4,096 bits) now finds it
with a few word reads and `lzcnt`/`tzcnt`. Order slots shrank from 32 to 16 bytes (quantity,
level, side and generation packed in one word), halving the table to 1 MB. The book also
keeps a `top_version` that changes whenever the best price or the size at it changes,
which the engine uses below.

Tried and reverted: a locality-preserving hash (consecutive order ids in neighbouring
slots). Ids live for different lengths of time, so after a while live ids collide in long
runs; linear probing degraded and the dense case went from 13 to 20 ns. The Fibonacci hash
stayed.

### OMS and order encoding

The OMS was already a direct array index by the slot encoded in the client order id: one
order's whole life (open, ack, fill or cancel) is 7 ns including the benchmark's own event
construction, about 2 ns per operation, with no hashing or allocation. Nothing there was
worth changing. What sits next to it on the way out was: `cpeed_t2t` now sends orders
from a pre-built frame per symbol (`ouch::EnterOrderTemplate`): the SoupBinTCP header and
every fixed OUCH field are encoded once, and an order writes only its token, shares and
price into bytes that are already ready for `send()`: 9.5 → 5.2 ns.

### Pre-trade risk

**1.2× faster while executing 2.5× more instructions.** The check used to test each limit
in turn and return at the first failure, and computed the notional limit with a divide.
Now every limit is evaluated, combined with bitwise OR and one branch; the buy/sell
dependent comparisons become conditional moves, and the notional check multiplies with an
overflow test. A version that kept the early returns and only removed the divide ran 42
instructions in 8.8 ns; the branchless one runs 98 in 6.8 ns, because the early-return
version's side-dependent branches mispredict when buys and sells alternate. Only a
rejected order works out which limit it broke, in the original priority order, so the
answer is the same (checked against the old code on a million orders that hit every
outcome).

### Engine

**1.3×.** Four changes, none visible from outside:

- *PnL is kept incrementally.* The kill-switch check on every event summed PnL over every
  instrument; each instrument's term is now refreshed only when its mid, position, cash or
  fees change, and the check is O(1). (`pnl_recomputed()` and a test keep it honest.)
- *Our own orders' visibility is cached.* Every event looked both our orders up in the
  order table to see what the public book shows of them; now that happens only after
  something that can change it (an event for our order id, an execution report, a reset).
- *The strategy's view is built once per event* and shared by `on_book` and `quote`; a
  strategy that declares `kIgnoresOnBook` skips it entirely.
- *Quotes are reused while the top of the book is unchanged.* A strategy that declares
  `kQuoteFromTopOfBook` (the market maker) gets its last answer back when the book's
  `top_version`, our position and our visible orders are as they were, except when our
  own order is the whole best level (the strategy then looks one level deeper). In the
  benchmark half of all market data events lands behind the best level and reuses the
  answer.

### The whole Binance path

**2.3×: 1.59 µs → 0.68 µs per message**, from the parser work plus the book sync no longer
calling `malloc`: its per-price maps now take nodes from a pool owned by the book
(`std::pmr`). One correction to earlier numbers: the benchmark used to publish 0.74 µs,
but its REST snapshot was older than the first buffered update, so the book never synced
and the engine never ran; the measured path was mostly buffering. The benchmark now syncs,
and the decisions check above confirms orders flow.

### What "lowest possible" means here

These are the costs of the software on a general-purpose CPU, measured on a shared VM.
On the same code, a tuned machine (section 5) removes most of the tail; kernel bypass
(section 6) removes most of the remaining tick-to-trade, which is now dominated by the
kernel (~1.5 µs of ~1.9 µs). Below that, firms move the parsing and the decision onto
FPGAs or the NIC. The parts of this pipeline that remain in software are at a few to a few
tens of nanoseconds each, and each number above says how it was measured.

## 8. The real NASDAQ day: order references, a direct-mapped table, and what did not work

Section 7 tuned each component on synthetic data. This section starts from the real day
instead (`tools/itch_refs.cpp`, the 11.2 GB file of 30 Jan 2019) and measures every
candidate there, on GitHub's runners, before keeping it.

### Measuring on a shared machine

The development VM was too noisy for this: the same build of `cpeed_itch` measured 67.8,
76.3, 79.8 and 113.2 ns/msg in four consecutive runs, because its last-level cache is
shared with other tenants. Two things made the numbers trustworthy:

- **A/B on a CI runner, interleaved.** `.github/workflows/itch-ab.yml` builds
  `cpeed_itch` from two git refs and runs them alternately (`scripts/ab_itch.py`): five
  rounds on the first 120 M messages held in memory, then the full day twice. All builds
  see the same machine state; the runner (AMD EPYC 9V74) repeats a configuration to within
  1-2%. The minimum of the five is reported.
- **Identical results, checked on every run.** `cpeed_itch` prints a digest of the final
  state: every price level of every book, every print, every live order, and the
  integrity counters. A change that is meant to be faster only must leave it unchanged on
  the full day (it is `fe7f01325acfb7f4` for 30 Jan 2019).

Instruction counts (Cachegrind) back up the timing where the question is "more or less
work", not "more or less waiting".

### Order references are not one sequence

The plan was a table indexed by reference number, on the assumption that NASDAQ hands out
references in increasing order. The day says otherwise:

| | |
|---|---|
| Adds (A, F, and U's new reference) | 134 M in the first 255 M messages; references 92 to 232 M |
| Adds below the largest reference seen so far | **75%** (worst: 11.6 M below) |
| Structure | many interleaved increasing runs; within a run steps of 4 to ~50, runs millions apart |
| Age of the order a message touches (newest reference minus its own) | median ~8 M references |

So "the last few thousand orders" is not one small region. But within each run, the
orders touched are still recent ones, and a direct-mapped table keeps each run's recent
orders together, which a hash spreads across the whole table.

### The direct-mapped order table

`itch::OrderTable` puts an order in slot (ref + 1) mod 2^24: a lookup is one load and
compare, a delete one store, no probing and no backward shift. An order still live when
its slot is needed again (2^24 references later) moves to the old hash table, kept as a
side table; so does anything arriving out of order. The side table can only hold a
reference if a reference at least 2^24 larger has been inserted, so misses and adds of new
references never look there. Equivalence: the hash table it replaced stays in the library,
and `tests/test_equivalence.cpp` and `fuzz/fuzz_itch.cpp` run both side by side on random
and adversarial streams (out of order, duplicate and huge references, a 64-slot window that
laps constantly); the real day ends in the same digest with either.

A/B on the runner (min of 5 rounds; full day: min of 2):

| Order table | First 120 M messages | Full day |
|---|---|---|
| Hash, 2^22 slots, 64 MB (before) | 58.2 ns | 61.0 ns |
| Hash, 2^24 slots, 256 MB | 51.2 ns (−12%) | |
| **Direct-mapped, 2^24 slots + side table** | **44.6 ns (−23%)** | **44.2 ns (−27.5%)** |

(A second run, on a slower instance of the same runner type: 71.3 → 56.7 ns on the first
120 M, 74.3 → 56.6 ns on the full day, −24%.) A bigger hash table helps too, because its
probe chains shorten; at equal memory the direct-mapped table is still 13% faster on these
runners. Window size: 2^23 −18%, 2^24 −20%, 2^25 −21% in the same run; 2^24 (256 MB) is the
default.

The `itch-day` workflow now runs the comparison on every run. On its runner of 31 Dec
(an older AMD EPYC 7763), same binary, full day:

| Order table | Full day | |
|---|---|---|
| Hash, 2^22 slots (before) | 69.3 ns | |
| Hash, 2^24 slots | 56.5 ns | −18.5% |
| Direct-mapped, 2^24 slots (default) | **55.2 ns** | **−20.3%** |

On this CPU most of the gain comes from the larger table, and direct mapping adds only 2%
over a hash table of the same size (13% on the EPYC 9V74). Both are kept as options
(`--table hash`, `--orders`); the default is the fastest on both machines.

The side table must be sized up front. With 2^24 slots it peaks at 1.42 M orders (most of
the 1.74 M live orders at peak are long-lived ones that lapped the window). Started small,
it rehashed twice during the day, and the per-message timing showed it: a 26 ms stall on
one message. It now starts at a quarter of the window (4 M slots, 64 MB), and the day runs
with 0 rehashes.

### What the cache simulator showed next

With the order table fixed, Cachegrind on 60 M real messages (no prefetch, to see the raw
misses) found the remaining misses in two places: adds writing order-table slots (the
first-stage prefetch covers these) and the input stream itself. The price ladders hardly
miss at all (L2 holds them); what they cost is **instructions**: ~310 instructions per
message, of which ~67 are the ladder search (a scalar scan of up to 8 levels, then binary
search for 20% of operations).

**A SIMD ladder search.** Each ladder now keeps its levels' prices as ordering keys in an
array of their own, in the same allocation as the levels (`LevelStore`). The search checks
the best level first (a third of all operations: two compares), then compares eight keys
at once with SSE2 (baseline x86-64, so the default build has it), up to 32 levels deep,
and only then falls back to binary search; moves of up to eight levels are inline loops
instead of `memmove` calls. Getting it to pay took three rounds of instruction counting
on the real day:

| Ladder (first 120 M messages) | Instructions | Runner, min of 5 |
|---|---|---|
| Scalar scan of 8 levels, then binary search (before) | 40.58 G | 57.3 ns |
| SIMD, first version | 43.43 G | |
| + best-level fast path, inline small moves, scan for short ladders | (on 20 M: 7.81 → 7.44 G) | |
| + `ctz` instead of `popcount` (below) | 41.44 G | **55.4 ns (−3.3%)** |
| same, without prefetching the key line | | 58.3 ns (+1.7%) |

On the full day: 56.8 → 55.3 ns (−2.6%), same digest. Two lessons. The first SIMD version
executed 7% more instructions than the scalar loop it replaced: two library `memmove`
calls per insert even for zero bytes, a counting loop for short ladders, and
`__builtin_popcount`, which on baseline x86-64 (no `-mpopcnt`) is a call into libgcc of
about 20 instructions. Because the keys ascend, the "below" mask of a chunk is always a run
of low bits, so the count is the number of trailing ones: `ctz(~mask)`, a single `bsf`.
And the gain depends on prefetching the key line in the second stage: without it the
search waits for that line and the SIMD ladder is slower than the scalar one.
`tests/test_equivalence.cpp` checks it against the old ladder (kept verbatim in
`tests/reference/itch_ladder_v1.hpp`) on 1.8 M operations on both sides, including prices
at 0 and 2^32 − 1.

Together, on the full day, same runner, same digest: **72.6 → 55.3 ns/message (−23.8%)**
against the previous version (hash table, scalar ladder).

### Tried on the real day and dropped

All measured with the A/B workflow; none changed the digest.

| Idea | Result on the runner |
|---|---|
| Prefetch the top 16 levels of each ladder (4 lines) instead of the best one | 44.6 → 46.3 ns: worse (−11% on the Intel VM: the gain did not carry over) |
| Book aligned to 64 bytes, both lines prefetched | 46.3 → 45.5: within noise |
| Book compacted to one 64-byte line (16-byte level vectors, symbol in a second line) | 57.1 → 57.8: no gain |
| Prefetch only the side the message touches (side from the add, or from the order slot) | worse on the VM: the extra slot load costs more than half the prefetches save |
| Branchless count over the last 8 levels instead of an early-exit scan | within noise on both machines |
| Prefetch distance 16 or 32 instead of 8 | within 1% (8 stays the default) |
| No second prefetch stage (best levels) | 2-3% slower: kept |

The ladder prefetch result is a reminder to measure on the target: on the Intel VM it
looked like an 11% win, consistent across runs; on the AMD runner it is a small loss.

### Bugs found on the way

- **Reference 2^64 − 1** (both tables, already in the published code): ref + 1 wrapped to 0,
  the empty-slot marker. A delete for that reference "found" an empty slot, decremented the
  live-order count and reported a book mismatch; an add created an order no lookup could
  find. The fuzzer never produced it; the differential test against the new table did,
  within seconds. References that do not fit the 47-bit key are now rejected up front.
- **Order book price overflow** (crypto engine): `price - base` was computed before the range
  check, so a corrupted market data packet with a price near INT64_MIN overflowed (undefined
  behaviour) and could wrap into the window. Found by a new fuzz target for the whole
  engine (`fuzz/fuzz_engine.cpp`: arbitrary market data, execution reports, resets and
  kills; checks that the incremental PnL always equals a full recomputation). The check is
  now an overflow-checked subtraction, and window bases outside ±2^40 are ignored.
- The full day also ran under ASan and UBSan with both tables: clean, same digest.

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
sits on 2 MB huge pages, and memory is locked.

| | |
|---|---|
| Messages | 368,366,634 (A 163.0 M, D 158.3 M, U 27.2 M, E 8.1 M, X 4.7 M, I 3.7 M, F 1.7 M, P 1.3 M, ...) |
| Symbols | 8,713 |
| Throughput, one core | **14.3 M messages/s**, 70.2 ns/message mean, I/O and decompression excluded |
| Per message (with a timestamp on every message: 12.8–13.1 M messages/s) | p50 **49 ns**, p90 160 ns, p99 **345 ns**, p99.9 518 ns, p99.99 1.6 µs |
| Peak live orders | 1,742,866 (order table: 4 M slots, 64 MB, never rehashed) |
| Integrity | 0 unknown order references, 0 duplicate references, 0 over-executions, **0 book/order-table mismatches** |
| Machine | GitHub Actions runner: AMD EPYC 9V74, 4 vCPUs, shared host |

Per message type (ns):

| Message | Share | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| add (A/F) | 44.7% | 49 | 99 | 259 | 394 |
| delete (D) | 43.0% | 59 | 136 | 320 | 468 |
| replace (U) | 7.4% | 185 | 320 | 518 | 789 |
| execute (E/C) | 2.2% | 49 | 117 | 283 | 419 |
| cancel (X) | 1.3% | 40 | 80 | 210 | 419 |

Replace is the expensive one: it is a delete and an add of a different reference number,
so two order-table probes (two likely cache misses) and two ladder updates.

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

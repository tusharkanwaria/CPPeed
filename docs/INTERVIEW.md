# Talking about this project

Notes for presenting CPPeed on a CV and in interviews for low-latency / quant developer roles.

## CV entry

**CPPeed: low-latency trading system (C++20)**, github.com/tusharkanwaria/CPPeed

- Wrote a NASDAQ TotalView-ITCH 5.0 feed handler that rebuilds the order books of all
  8,713 symbols from a full trading day (368 M messages) at 14.3 M messages/s on one core,
  p50 49 ns / p99 345 ns per message, with zero book inconsistencies; software prefetch of
  hash-table slots cut the cost per message by 34% and huge pages by a further 8%.
- Built a tick-to-trade loop: MoldUDP64 multicast with A/B arbitration and retransmission
  requests, full-market L3 books, and OUCH 4.2 orders over SoupBinTCP; ~1.9 µs from the
  kernel's receive timestamp to the order's `send()`, ~450 ns of it in user space.
- Compared spin (`recvmmsg`), epoll and io_uring receive paths with kernel timestamps;
  implemented io_uring on raw system calls and halved its wake-up latency with
  `DEFER_TASKRUN`.
- Lock-free shared-memory market data (seqlock top-of-book table, broadcast ring with
  overrun detection) and an asynchronous binary logger (~25 ns per call).
- Measurement and correctness: TSC timing with coordinated-omission correction and
  hardware counters; huge pages and `mlockall`; libFuzzer targets for every wire parser;
  GCC/Clang CI with ASan, UBSan, TSan and clang-tidy.
- Made every hot-path component faster and proved each change kept behaviour identical
  (old code kept as a reference for differential tests and fuzzing; whole-system order
  hashes compared across versions): Binance JSON 3.6× (SWAR decimals, schema-exact
  parsing, multiply instead of divide), order book worst case 3×, engine 1.3×.
- Built the exchange side: a price-time matching engine (limit, market, IOC, cancel,
  replace; 32-byte order nodes with the slot encoded in the order id, intrusive FIFO
  levels, a two-level bitmap for the next price): 19 ns per fill, 12.8 M commands/s on a
  mixed 16-book session, 4.0× a `std::map`/`std::deque` book; 0 differences from a
  reference engine over 2 M commands. It runs the venue: OUCH orders in, its own ITCH out
  on A/B multicast.
- Also: a deterministic trading engine (~50 ns market data to decision), a Binance
  adapter and order gateway from the socket up, and a paper exchange with queue position,
  whose backtests reproduce live sessions bit for bit.

Pick the bullets closest to the role. For low-latency developer roles lead with ITCH, the
tick-to-trade loop and the measurement; for quant-dev roles add the paper exchange and
backtest validation.

## The two-minute walkthrough

1. **Shape.** "Everything is one event type and one clock. Market data, fills, operator
   commands all become 56-byte `InputEvent`s; the engine has no other input. So the same
   engine runs in a simulator, on live Binance data, and in backtests, and any session
   replays exactly."
2. **Hot path.** "One call chain: book update, strategy, risk, OMS. No allocation, locks or
   virtual calls. The book is an open-addressing hash table of orders plus a flat price
   ladder, about 15 ns per update."
3. **Honesty of results.** "The paper exchange models latency, queue position and fees,
   because those are what kill naive strategies. With 150 ms latency, even a market
   maker's quotes mostly fill as taker. I validate the backtester with a null test (random
   walk: every strategy loses its costs) and a planted signal (it finds it and keeps it out
   of sample)."
4. **Order gateway.** "Slow strategies trade through a signed Binance
   REST gateway: paper, then testnet, then live behind explicit flags. The hard part is not
   sending orders, it's knowing what happened to them. Every order has a client id written
   to an atomically replaced state file *before* it is sent; a crash or a `-1007`
   (execution status unknown) is resolved by looking the id up, never by resending. It's
   tested against a fake exchange that verifies signatures and injects rate limits,
   unknown statuses, partial fills and crashes mid-order."
5. **The NASDAQ path.** "I took the same ideas to a real exchange protocol: a full NASDAQ
   ITCH day, 368 million messages, every symbol's book, 70 ns a message on one core, and
   on a complete day any slip shows up as an order reference the handler has never seen:
   there were none. Then a venue simulator publishes that over MoldUDP64 on two multicast
   lines with packet loss, my client arbitrates and recovers gaps, and sends OUCH orders;
   kernel receive timestamp to order out is about 2 µs on loopback."
6. **What I'd do next.** "Kernel bypass (AF_XDP zero-copy or ef_vi) on a real NIC with
   hardware timestamps, which is where the remaining microseconds are; then SBE feeds."

## Questions to expect, with answers grounded in the code

**Walk me through your ITCH book. Where does the time go?**
Most messages are adds (45%) and deletes (43%). A delete carries only the order reference,
so it is a hash lookup in a table of up to 1.7 M live orders (64 MB): a cache miss, and a
TLB miss on 4 KB pages. The ladder update after it is cheap because the level is almost
always within a few entries of the best. So the levers were: 16-byte slots (four per line),
huge pages for the table (−8%), and prefetching the slot of the message K ahead while
processing the current one, which hides most of the miss: 106.9 → 70.2 ns per message on
the full day.
(`itch/book.hpp`, `apps/cpeed_itch.cpp`)

**How does your matching engine find an order to cancel without a hash map?**
It assigns the ids. An id is `generation << slot_bits | slot`: the slot is where the order's
32-byte node lives in a pool allocated up front, so a cancel is one array index and one
compare of the stored id. When an order leaves, its slot's generation goes up, so an old
id (a cancel racing a fill) no longer matches the node now in that slot and is rejected;
a test with the generation bump removed finds 43,281 differences from the reference. Ids
stay below 2^47 so they fit an ITCH order reference. (`exchange/matching_engine.hpp`)

**How do you know the matching engine is right?**
A reference engine written to be obviously correct (`std::map` of `std::deque` per side,
`tests/reference/naive_exchange.hpp`) runs the same commands, and every fill, rest,
cancel, reject and queue is compared; random tests, a fuzzer and a 2-million-command
battle test. Bugs planted by hand (off-by-one limit, LIFO instead of FIFO, missing
generation bump, a wrong level total, a wrong remaining size) are each caught. And the
engine's ITCH output is read back by the feed handler, which must rebuild the same books.

**Where is its tail latency from?**
Cache misses, not code paths: on a mixed session every kind of command has a p99 around
400–600 ns on the VM (200–300 ns on the CI runner). An insert touches the node of the order ahead of it in the queue, a
cancel both neighbours, all in a 6 MB pool; a level layout with contiguous orders would
move memory on every cancel instead. Not tried yet, and I would measure before claiming.

**How far ahead do you prefetch, and why?**
Far enough that the line arrives before it is needed: memory latency ~80–100 ns over ~50 ns
per message means 2+ messages; measured, the gain flattens at 4–8 (97 → 56 ns on synthetic
data), and further ahead adds nothing but risks evicting lines before use.

**How do you know the books are right?**
On a full day every execute, cancel, delete and replace must refer to an order already seen;
there were 0 unknown references in 368 M messages, 0 over-executions, and every level agrees
with the order table. The same code is checked against a map-based reference model on
synthetic days fed in random chunk sizes, and fuzzed with a "levels equal the sum of their
orders" invariant.

**Why a sorted vector per side instead of `std::map` or a price-indexed array?**
`std::map` is a pointer chase per level. A flat array indexed by price is what my crypto
book uses, but ITCH prices span $0.0001 to $200,000 with orders far from the touch. A
vector with the best level at the back makes the common case (near the touch) a scan of a
few contiguous entries and an insert that moves a few bytes; binary search covers the rest.

**What happens when line A drops a packet? Both lines?**
Line B's copy fills it; the receiver delivers from the first copy of each sequence number
and drops the other. If both lose it, later packets are held, and after the arbitration
delay (50 µs) the receiver asks the retransmission server for exactly the missing range,
re-asking every few ms until it arrives. Heartbeats carry the next sequence number, so a
loss at the end of a burst is noticed too. (`mold/moldudp64.hpp`)

**Spin vs epoll vs io_uring: what did you find?**
Spinning on `recvmmsg`: wake-up p50 1.6 µs. epoll: ~12 µs, the cost of being scheduled back
in. io_uring was slowest at first (32 µs): completions for socket receives are posted by
task work that has to interrupt the thread. With `DEFER_TASKRUN` the polling thread
produces them itself: 15 µs, still behind spinning for two sockets. io_uring wins on many
fds and big batches, or with SQPOLL, not on one hot multicast socket.

**How does your seqlock avoid undefined behaviour?**
A naive seqlock copies the payload with plain loads while the writer stores: a data race,
UB in C++. The payload is held as `std::atomic<uint64_t>` words accessed relaxed, with a
release fence after the writer makes the sequence odd and an acquire fence before the
reader rechecks it (Boehm's construction). TSan doesn't understand standalone fences, so
under TSan the code switches to release stores / acquire loads, which are also correct.

**Why a broadcast ring rather than an SPSC queue per consumer?**
Market data is one producer, many readers, and the producer must never wait for a slow
reader. Each slot stores the sequence written into it, so a reader can distinguish "not yet
written" from "overwritten"; a lapped reader skips ahead and counts what it lost. Adding a
reader costs the producer nothing.

**How do you timestamp, and what can go wrong?**
`rdtsc` (no syscall, ~20 cycles), fenced with `lfence`/`rdtscp` around timed regions,
calibrated against `CLOCK_MONOTONIC_RAW`. It must be invariant (constant rate, ticking in
C-states), which the program checks. In VMs the TSC can be offset per vCPU: my logger first
printed negative times for records stamped on another core, so its clock now starts before
the thread that uses it and differences are signed.

**What is coordinated omission?**
A closed-loop benchmark waits for each response before sending the next, so during a stall
it stops sending and records one slow sample instead of the hundreds of requests that would
have queued. The histogram back-fills those samples for fixed-rate tests
(`record_corrected`), and the venue publishes on its own clock, so a slow client shows up.

**What does your async logger cost and why is it fast?**
~25 ns: no formatting, no allocation, no syscall on the hot path. It stores the format
pointer, a TSC and the raw argument bytes in a fixed record in an SPSC ring; another thread
formats. Strings must be literals or copied into a fixed `log::Str`. If the ring is full it
drops and counts rather than blocking.

**How do you know an optimisation didn't change behaviour?**
Three ways. The replaced code stays in the repo verbatim (`tests/reference/*_v1.hpp`) and
the new code is compared with it on millions of random and mutated inputs, and under
libFuzzer. Whole-system decisions are fingerprinted (order hashes, PnL, counters from
simulated sessions, every strategy through the Binance adapter, ITCH books) and must
match the previous commit exactly. And the instruction count per operation (Callgrind)
backs up the timing, which on a shared VM is noisy. The differential test found a real
bug in the old code the first time it ran: signed overflow in the decimal parser.

**Your risk check executes more instructions now. How is it faster?**
It used to return at the first failed limit; the buy/sell-dependent tests were branches,
and they mispredict when sides alternate. Now every limit is evaluated and combined with
bitwise OR into one rarely-taken branch, the side-dependent parts become conditional
moves, and the notional limit multiplies (with an overflow check) instead of dividing.
98 instructions in 6.8 ns beat 40 in 8.3 ns. A failing order then works out which limit it
broke, in the old priority order, so the result is identical.

**Have you seen the compiler undo an optimisation?**
Yes: GCC deleted my prefetches. A helper whose only effect was `__builtin_prefetch` looked
pure to GCC, so calls to it (whose "result" was unused) were removed and the binary had
no prefetch instructions; the "optimised" handler was 50% slower than the old one. Fixed
with `[[gnu::always_inline]]`, and I now check `objdump` for the instruction.

**What was the biggest single win on real exchange data?**
The ITCH order table. Every delete, cancel, execution and replace carries only an order
reference, so that lookup is the core of the handler. It was a hash table; I replaced it
with a table indexed directly by reference (slot = ref mod 2^24), with the old hash table
on the side for orders that outlive their slot. On the full NASDAQ day of 30 Jan 2019 that
is 61.0 → 44.2 ns/message (−27%) on one runner type and 69.3 → 55.2 (−20%) on another,
same final state. The interesting part: I assumed NASDAQ's references increase, measured
it, and they don't. 75% of adds are below the largest reference seen so far; they come in
many interleaved increasing runs. It still works because within each run the orders being
touched are recent, and direct mapping keeps them together where a hash scatters them.
Honest split: part of the gain is just a bigger table (shorter probe chains). At equal
size, direct mapping is 13% faster on an EPYC 9V74 but only 2% on an EPYC 7763; I report
both.

**How do you measure a 5% change on a shared machine?**
I couldn't on my VM: the same binary ran 68 to 113 ns/msg depending on the neighbours. So
the A/B runs on a CI runner (`itch-ab.yml`): both builds alternate, five rounds on 120 M
real messages held in memory plus the full day; min and median per build. Repeat runs
agree to 1-2%. And every run prints a digest of the final books and live orders, so a
speed-only change that alters results is caught immediately.

**Tell me about an optimisation that did not transfer.**
Prefetching the top 16 levels of each price ladder was 11% faster on the Intel VM,
consistently, and 4% slower on the AMD runner. A 64-byte book layout, a branchless level
search and side-specific prefetching were all neutral or worse there. They are documented
as tried and dropped (LATENCY.md, section 8): measure on the machine you deploy on.

**Has differential testing found real bugs?**
Two in this project beyond the decimal overflow. Order reference 2^64 − 1: ref + 1 wrapped
to 0, the empty-slot marker, so deleting it decremented the live count of the published
hash table and reported a book mismatch. The coverage-guided fuzzer never produced it;
running the old and new tables side by side on adversarial streams did, in seconds. And a
new whole-engine fuzzer found `price - base` overflowing (undefined behaviour) in the
crypto order book for a corrupted price, because the subtraction ran before the range
check.

**How did you make the JSON parsing 3.6× faster without losing correctness?**
Binance always sends the same layout, so a schema-exact parser matches it in one pass of
literal compares and falls back to the general parser for anything else, before touching
any state. Numbers: two 8-byte loads per decimal (find the dot with a bit trick and
`tzcnt`, convert eight digits with three multiplies), and conversion to ticks multiplies by
a precomputed reciprocal instead of dividing. The envelope is no longer scanned to find
where the payload ends before the payload is parsed.

**Why not kernel bypass?**
It needs a NIC that supports it (Solarflare, Mellanox, or AF_XDP zero-copy drivers). On
loopback or in a VM AF_XDP runs in copy mode and is slower than the socket path, so I would
be publishing a misleading number. The receive path is isolated in `net/` for when there is
hardware; the in-process part (~450 ns) is already a small share of tick-to-trade.

**Why a single-threaded engine?**
Tick-to-trade is then one function-call chain with zero cross-core hops (~50–100 ns each on
modern CPUs), and the engine is deterministic, so replay and debugging are trivial. Work
that must not block it (journaling) goes through SPSC queues to other threads. To scale,
shard instruments across engines, one per core. See `cpeed_sim --threaded` for the pinned
pipeline variant.

**How does your SPSC queue avoid false sharing and contention?**
Head and tail are on separate 64-byte cache lines. Each side keeps a cached copy of the
other side's index and only reloads it (acquire) when the queue looks full or empty, so the
common case touches no shared line. Release stores publish the slot before the index.
(`spsc_queue.hpp`)

**How do you delete from an open-addressing table without tombstones?**
Backward-shift deletion: after removing a slot, walk the probe chain and move back any
entry whose home position allows it, so chains never contain holes. (`order_book.hpp`,
`erase`)

**How do you keep a local order book in sync with Binance?**
Buffer the diff stream, fetch a REST snapshot, refetch if the snapshot is older than the
first buffered update, drop updates with `u <= lastUpdateId`, then require each update's
`U` to be `local + 1`; any skip means a lost message, so discard the book and resync.
Tested against a model exchange with in-flight messages, stale snapshots and lost updates.
(`binance/book_sync.hpp`)

**Why integers for prices?**
Floating point cannot represent 0.01 exactly, so sums drift and equality breaks. Prices
are ticks, quantities lots, both `int64`, converted from Binance's decimal strings exactly;
a value off the tick grid is rejected, not rounded.

**How do you know your backtest isn't lying?**
Three ways. (1) Live/backtest equivalence: a recorded session replays to the same orders and
PnL. (2) Null test: on a random walk every strategy loses about its costs. (3) Planted
signal: on data with a real trend the backtester finds it and it survives out of sample.
Plus an independent review of the fill model, which caught liquidity being reused across
consecutive taker orders.

**How do you avoid overfitting a backtest?**
Walk-forward: choose parameters only on data before each test period, report only the test
periods. Keep grids small and count every idea tried. Require a minimum number of trades
before a setting can be chosen (one walk-forward picked a setting with 3 trades in 3 years).
Compare with the right benchmark, here holding the same exposure. Keep a period you never
look at until the end.

**What is look-ahead bias? Give an example you found.**
Using information that wasn't available at decision time. Replaying a candle as
open→low→high→close for up bars decides the path using the close. A dip-buyer then buys the
exact low of every up bar: +38% in a week, versus −30% on the real trade sequence.

**What is queue position and how do you model it?**
At a price level, orders fill first-in-first-out. A new order joins behind everything
displayed. Trades at that price consume the queue ahead first; unexplained shrinkage is
treated as cancellations spread evenly. Fill only when the queue ahead is gone, or when
the market trades through the price. (`paper_exchange.hpp`)

**What are markouts?**
The mid price move N seconds after each fill, signed by our side. Consistently negative
markouts mean adverse selection: we get filled just before the price moves against us,
which is what happens to slow market makers.

**Tick-to-trade vs round trip?**
Tick-to-trade is internal reaction time: the triggering packet in at the NIC to our order out
at the NIC. Round trip is order out to ack back, dominated by the exchange. `cpeed_t2t`
reports three layers: kernel receive timestamp → `send()` (~1.9 µs), packet in user space →
`send()` (~450 ns), and the venue's wire-to-wire view on the host (~6 µs). Real tick-to-trade
at the NIC needs hardware timestamps, which the code requests when the NIC has them.

**What would you change for production?**
Kernel-bypass networking (ef_vi / DPDK / AF_XDP zero-copy) with NIC hardware timestamps;
running on isolated, `nohz_full` cores (the pinning, spin loops and huge pages are in the
code; the machine tuning is not); OUCH replace and cancel flows and multiple orders per
side; an `mmap`-backed journal; on the crypto side, SBE feeds and WebSocket order entry in
place of REST polling.

**An order times out. What do you do?**
Never resend blindly: the order may have executed. `cpeed_trader` saves the client order id
before sending; on a timeout, 5xx or `-1007` it queries the order by that id. "Does not
exist" only counts after two lookups a second apart (the order may still be in flight);
if the outcome stays unknown, it halts with the order still recorded as pending, and the
next start resolves it. Only a 429 (rejected before the matching engine) is retried.

**How do you know your position is right?**
Two sources of truth that must agree: the state file (every fill, net of commission in
whichever asset it was charged) and the exchange balance. If the account holds less than
the program believes it bought, it halts rather than trading on a wrong position.

**How do you keep backtest and live trading from diverging?**
One engine and one code path: live and backtest differ only in where bytes come from, and a
recorded session replays to the same orders and PnL. Strategies computed outside the C++
code reach the trader only as a target-weights file, which it validates and executes with
its own safety rails.

## Be ready to say what it is not

It has not traded real money yet (the trader runs on testnet first). Speed numbers are
from cloud VMs (no isolated cores, hardware counters hidden); tick-to-trade is over
loopback, not a NIC; there is no kernel bypass. The strategies included are examples that exercise the engine,
not a claim of profit. Saying this plainly reads as competence in these interviews.

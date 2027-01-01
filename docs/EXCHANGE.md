# The exchange side

CPPeed's other half: a matching engine (`include/cpeed/exchange/`), the venue that puts
it behind OUCH order entry and an ITCH multicast feed (`cpeed_venue --exchange`), and the
tools that check it against a reference engine (`cpeed_exchange`, the tests and a fuzzer).
Also here: hourly VWAP per symbol from an ITCH feed (`cpeed_vwap`), because it is
the first thing anyone computes from the prints an exchange publishes.

## 1. What the engine does

- Price-time priority on many instruments, each with its own price grid (minimum price,
  tick, number of levels). Prices are in ITCH units (1/10,000 USD); a price off the grid or
  between ticks is rejected.
- Limit and market orders, day (the unfilled part rests) or immediate-or-cancel; partial
  fills across as many resting orders and levels as needed.
- Cancel all or part of an order. A partial cancel keeps time priority.
- Replace: new price and size under a new order id, at the back of the new price's queue
  (as NASDAQ's OUCH replace and ITCH `U`). A replace to a marketable price is a cancel
  followed by a new order that trades first.
- Every event goes to a `Sink` (a template parameter, no virtual calls): fills with both
  sides' owners and references, rests, cancels, replaces. `ItchOut` turns them into ITCH
  5.0 (`R` and `H` at the start, then `A`, `E`, `X`, `D`, `U`), framed as NASDAQ's
  BinaryFILE, so anything that reads ITCH reads the engine's market data.

Not implemented: self-trade prevention, auctions (opening and closing crosses), hidden
and reserve orders, and persistence or snapshots of the book.

## 2. Design

Nothing on the order path allocates, hashes or walks a tree.

- **Orders** live in a pool of 32-byte nodes allocated up front. The engine assigns order
  ids and encodes the node's slot in them: `id = generation << slot_bits | slot`. Finding
  an order is one array index and one compare; an id of an order already gone has the
  wrong generation and is rejected, so a stale id can never cancel the order that reused
  its slot. Generations wrap below 2^(47 − slot bits), so ids fit ITCH's order reference as
  exchanges issue it (and as CPPeed's own ITCH order table stores it).
- **A day limit order takes its slot before it matches**, so its fills and its resting
  remainder carry the same id. IOC and market orders never rest and get ids outside the
  pool (top bit set). A day order that fills completely gives its slot back at once.
- **Price levels** are an array per side, indexed by `(price − min) / tick`. Each level is
  an intrusive FIFO through the nodes (head, tail; prev, next): time priority is list
  order, a cancel unlinks in O(1), and a level keeps its total size and order count for
  the feed.
- **The next best price** after a level empties comes from a two-level bitmap per side (a
  bit per level, a bit per 64-level word): two or three `lzcnt`/`tzcnt` instructions,
  however far away the next level is.

## 3. How it is checked

**A reference engine.** `tests/reference/naive_exchange.hpp` is written to be obviously
correct: each side a `std::map` from price to a `std::deque` of orders in arrival order,
and a hash map from order id to where it rests. It does not assign ids; it is told the
ids the engine gave and checks everything else. `tests/reference/exchange_diff.hpp` runs
both on the same commands and compares every event (maker, price, size, what the maker
has left, both owners and references, match numbers), every reject, and the books level by
level and queue by queue.

| Check | Commands | Differences |
|---|---|---|
| `cpeed_exchange_tests`: random commands on three grids (one of 64 levels, one of 5,000, one with a 500-unit tick), prices off the tick and off the grid, zero sizes, unknown instruments, stale and made-up ids; a pool of 1,024 orders that fills up (36,031 book-full rejects) | 480,000 | 0 |
| `cpeed_exchange --check 2000000`: 16 books holding 65,536 orders, the benchmark's order flow, a pool of 131,072 orders (it fills: 21,133 rejects); also in CI on every push | 2,065,536 | 0 |
| `fuzz_exchange` (libFuzzer in CI; 2,000,000 inputs of the random driver under ASan and UBSan locally) | | 0 |
| The engine's ITCH output read back by `itch::MarketBooks`, compared with the engine's books | at every checkpoint | 0 |

**The tests catch planted bugs.** Each of these, put into the engine by hand, fails the
unit test:

| Planted bug | Differences found |
|---|---|
| A limit order stops one level short of its limit price | 239 |
| A fill reports the maker's remaining size wrong when it is 7 | 107,964 |
| A partial cancel does not reduce the level's total | 45 (and 45 ITCH book mismatches) |
| A freed slot keeps its generation, so a stale id finds the next order in it | 43,281 |
| A new order joins the front of a one-order queue instead of the back | 387 |

**End to end.** The benchmark's 4-million-command session written as an ITCH file
(`cpeed_exchange --session FILE`) and read by the ITCH feed handler: 4,238,069 messages,
0 unknown references, 0 book/order-table mismatches, never crossed in 1,021,458
top-of-book changes, and the same 180,384 live orders at the end as the engine.

## 4. Performance

`cpeed_exchange` on two machines, one TSC read per operation (loop overhead included), no
isolated cores: GitHub's `ubuntu-24.04` runner (the `exchange` job in CI, which puts its
table in the job summary; this run an Intel Xeon 6973P-C at 2.6 GHz), and the 2-vCPU cloud
VM used for the other numbers in this repository (Intel Xeon, 2.3 GHz), where rows move by
up to ±20% from run to run.

| Operation | Runner p50 | p99 | VM p50 | p99 |
|---|---|---|---|---|
| Passive add and cancel, 16,384 orders resting (the pair) | 25 ns | 26 ns | 30 ns | 43 ns |
| Limit order that fills one resting order | 19 ns | 20 ns | 24 ns | 25 ns |
| Cancel, in random order, of 65,536 resting orders | 26 ns | 160 ns | 31 ns | 139 ns |
| Replace to a new price, 65,536 resting | 68 ns | 129 ns | 73 ns | 153 ns |
| Market order sweeping 16 orders on 4 levels | 77 ns | 98 ns | 101 ns | 118 ns |

A mixed session: 4 million commands on 16 books that start with 65,536 resting orders
(55% limit orders around a wandering mid, one in eight marketable and one in ten IOC; 5%
market orders; 28% cancels; 12% replaces). The session is generated by running it, so
cancels and replaces target orders that are still resting, except one in twenty that
races a fill.

| Engine | Runner: commands/s | p50 | p99 | VM: commands/s | p50 | p99 |
|---|---|---|---|---|---|---|
| `MatchingEngine`, events only | 12.8 M | 52 ns | 283 ns | 8.4 M | 66 ns | 501 ns |
| `MatchingEngine` publishing ITCH 5.0 (136.9 MB for the session) | 9.1 M | 86 ns | 394 ns | 6.4 M | 118 ns | 557 ns |
| The textbook design: `std::map` + `std::deque` + `std::unordered_map` (the reference engine) | 3.2 M | 191 ns | 935 ns | 2.3 M | 250 ns | 1,391 ns |

The engine is 4.0 times the textbook design on the runner and 3.7 times on the VM.

**Where the time goes.** By command on the VM, p50 / p99: a limit order that rests 49 / 417
ns, one that trades 111 / 473 ns, IOC and market orders 83 / 445 ns, a cancel 38 / 403 ns, a
replace 153 / 584 ns (on the runner: 42 / 197, 80 / 258, 58 / 234, 34 / 197, 111 / 295).
Every kind has about the same tail: it is cache misses, not any one slow path. 16 books × 8,192 levels × 2 sides of 24-byte levels is 6 MB, and the 180,000 live
orders another 6 MB; an insert must touch the node of the order before it in the queue,
and a cancel both neighbours. A layout with each level's orders contiguous would trade
those misses for moving memory on cancels; it has not been tried.

The output buffer is touched before the run, as a publisher's ring would be. Without that
the first write to each new page was a page fault inside the timing (p99.9 3.4 µs
instead of 0.8 µs).

## 5. The venue as an exchange

`cpeed_venue --exchange N` runs the engine instead of replaying a day:

- N commands of synthetic order flow (the benchmark's mix) on `--symbols` books (default
  8: X0 to X7, $10.00 to $91.91 in cents), generated while the feed goes out, a few
  packets ahead of what has been sent. What goes out on the A/B multicast lines is the
  engine's own ITCH output, with retransmission from the same buffer.
- The client's OUCH 4.2 orders enter the same engine and trade by price-time priority with
  the flow. Day orders rest and appear on the feed like everyone else's; OUCH cancels take
  off all or part of them.

| OUCH in | Engine | OUCH out |
|---|---|---|
| Enter, IOC (TIF 0) | `submit`, `Tif::Ioc` | Accepted, an Executed per fill (liquidity R), Canceled (reason I) for what did not fill |
| Enter, any other TIF | `submit`, `Tif::Day` | Accepted, Executed per fill; the rest rests. Later fills against it: Executed (liquidity A) |
| Cancel, shares to leave open | `cancel(id, open − leave)` | Canceled (reason U) with the decrement |
| Unknown stock, zero size, price off the grid | rejected before or by `submit` | Rejected (S, Z, X) |
| Enter after the session has closed | not matched | Rejected (C, exchange closed) |

When the flow is done the exchange closes, and only then announces the end of the session.
The integration test found why the order matters: an order still in flight traded after
the end of session had been sent, so its execution was published past the end, where a
client that had already left never saw it (1 run in 3 under ASan on a loaded VM). Now such
an order is rejected as the exchange being closed. At the end the venue compares the books
rebuilt from everything it published with the engine's and exits with an error if they
differ. `tests/t2t_integration.py` runs it twice:
with `cpeed_t2t` trading against it over lines that each lose 4% of packets (every
message must arrive, in order; the client's orders must trade; the books must match), and
with a scripted OUCH client that rests day orders, cancels one in full and one in part,
sells into the bids, and sends orders the venue must reject.

## 6. Hourly VWAP from ITCH

`cpeed_vwap FILE out.csv` writes one row per symbol and hour with prints: the
hour's prints, volume and VWAP, and the volume and VWAP of the day so far.

- What counts is what NASDAQ marks as a print: executions (`E`, priced from the order
  book), executions with price (`C`) only when printable, trades against non-displayed
  orders (`P`), and crosses (`Q`: the opening, closing, halt and IPO auctions;
  `--no-cross` leaves them out).
- A broken trade (`B`) takes its print back out of the hour it was in. Every print is kept
  as a 24-byte record (match number, locate, hour, price, shares); match numbers arrive in
  increasing order, so a break is a binary search.
- Sums are exact: 128-bit integers of price units × shares, rounded once at the end.

It is a `MarketBooks` listener: a listener that declares `on_print` gets every print with
its match number, and one that does not pays nothing. That took two tries, both measured
with callgrind on the default handler. Passing the match number to the book's shared
execution path as two more arguments changed nothing in the code that runs, but GCC then
stopped inlining the order table's insert and the ladder's remove into it: +10 instructions
per message. Passing them through a field that only a print listener writes fixed that;
but as long as `cpeed_itch` also instantiated `MarketBooks<HourlyVwap>` (it had a `--vwap`
option), the second instantiation again changed what GCC inlined into the first, and
forcing one function inline only pushed the next one (the SIMD ladder search) out of line.
So VWAP is a program of its own, and `cpeed_itch` is back to the old instruction count
(681.4 M for the first 2 M messages of a synthetic day, before and after).

On the full NASDAQ day of 30 January 2019 (368 M messages, 8,713 symbols, streamed on the
VM): 46,188 rows from 9,580,801 prints and 1,408,898,528 shares, all 116 broken trades found
and removed, 390 MB of print records.

AAPL that day, the regular-session hours (it reported earnings the evening before; the
file also has rows from 04:00 to 19:00 for the pre- and post-market):

| Hour | Prints | Volume | VWAP | Day VWAP |
|---|---|---|---|---|
| 09:00 | 20,324 | 3,042,372 | 162.2992 | 162.3053 |
| 10:00 | 14,328 | 1,588,437 | 161.6725 | 162.1052 |
| 11:00 | 9,827 | 1,112,405 | 162.5848 | 162.1922 |
| 12:00 | 8,602 | 955,456 | 162.4205 | 162.2229 |
| 13:00 | 6,875 | 743,287 | 162.9916 | 162.2959 |
| 14:00 | 18,836 | 2,225,302 | 164.5569 | 162.7961 |
| 15:00 | 18,589 | 2,051,812 | 165.3186 | 163.2234 |
| 16:00 | 363 | 2,374,997 | 165.2517 | 163.5560 |

The 16:00 hour is almost all the closing cross: 2.37 M shares in 363 prints, at a VWAP of
165.25. The day VWAP in the last row of the file (19:00) is 163.5602, the same as the
feed handler's own per-symbol total (no AAPL trade was broken that day).

## 7. Programs and files

| | |
|---|---|
| `include/cpeed/exchange/matching_engine.hpp` | the engine |
| `include/cpeed/exchange/itch_out.hpp` | its events as ITCH 5.0 |
| `include/cpeed/itch/vwap.hpp`, `apps/cpeed_vwap.cpp` | hourly VWAP listener and program |
| `apps/cpeed_exchange.cpp` | benchmarks, the mixed session, `--check N` battle test, `--session FILE` |
| `apps/cpeed_venue.cpp` | `--exchange N`: the engine behind OUCH and MoldUDP64 |
| `tests/test_exchange.cpp`, `tests/reference/` | the differential test and the reference engine |
| `fuzz/fuzz_exchange.cpp` | the fuzz target |

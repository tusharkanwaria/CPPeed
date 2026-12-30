// cpeed_hotpath: one benchmark per hot-path component, with fixed inputs, so that each
// optimisation can be measured before and after on the same machine:
//
//   feed handlers   Binance depth/trade JSON, decimal strings, binary feed + A/B
//                   arbitration, ITCH 5.0 into full-market books
//   order book      L3 add/cancel near the touch, and in a sparse book where the best
//                   level empties and the next one is far away
//   OMS             open -> ack -> fill / cancel cycles
//   risk            pre-trade checks on new orders
//   engine          market data event -> book -> strategy -> risk -> OMS -> order
//
// Each row reports the mean (best of several runs, no timer inside the loop) and the
// per-operation distribution (one TSC read per operation; includes loop overhead).
//
// Under Valgrind (scripts/count_instructions.sh) each measured loop runs once with
// instruction counting switched on only around it: instructions per operation are a
// deterministic measure on machines where timing is noisy and the PMU is hidden.
//
//   cpeed_hotpath [--core N] [--only NAME] [--json FILE]
#include <algorithm>
#include <array>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>
#include "cpeed/binance/driver.hpp"
#include "cpeed/binance/messages.hpp"
#include "cpeed/decimal.hpp"
#include "cpeed/engine.hpp"
#include "cpeed/feed_handler.hpp"
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/itch/synthetic.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/oms.hpp"
#include "cpeed/ouch/ouch42.hpp"
#include "cpeed/ouch/soupbintcp.hpp"
#include "cpeed/order_book.hpp"
#include "cpeed/paper_exchange.hpp"
#include "cpeed/pipeline.hpp"
#include "cpeed/protocol.hpp"
#include "cpeed/risk.hpp"
#include "cpeed/sim_exchange.hpp"
#include "cpeed/sys/cpu.hpp"
#include "cpeed/sys/tsc.hpp"
#if __has_include(<valgrind/callgrind.h>) && !defined(CPEED_NO_CALLGRIND)
#include <valgrind/callgrind.h>
#define CPEED_CALLGRIND 1
#endif

using namespace cpeed;
namespace bn = cpeed::binance;

namespace {

volatile std::uint64_t g_sink;
// Tells the compiler memory may have changed: stops it hoisting a pure parse of an
// unchanging input out of the measured loop.
inline void clobber() { asm volatile("" ::: "memory"); }
const sys::TscClock g_clock;
std::string g_only;
FILE* g_json = nullptr;
bool g_first_json = true;

struct Result {
    double mean_ns;
    LatencyHistogram h;  // ticks
};

void report(const char* name, const Result& r, const char* unit = "op") {
    const double t = g_clock.ticks_per_ns();
    auto q = [&](double p) { return static_cast<double>(r.h.percentile(p)) / t; };
    std::printf("| %s | %.1f ns/%s | %.0f | %.0f | %.0f | %.0f |\n", name, r.mean_ns, unit, q(50), q(99), q(99.9),
                static_cast<double>(r.h.max()) / t);
    std::fflush(stdout);
    if (g_json) {
        std::fprintf(g_json, "%s\n  \"%s\": {\"mean_ns\": %.2f, \"p50\": %.0f, \"p99\": %.0f, \"p99_9\": %.0f}",
                     g_first_json ? "" : ",", name, r.mean_ns, q(50), q(99), q(99.9));
        g_first_json = false;
    }
}

bool wanted(const char* group) { return g_only.empty() || g_only == group; }

// Runs `body(k)` for k in [0, n): mean from the best of `reps` untimed passes, then one
// pass with a TSC read per operation. `reset()` runs before every pass, untimed.
template <class Reset, class Body>
Result measure(const char* name, std::size_t n, Reset&& reset, Body&& body, int reps = 5) {
    Result r{1e300, {}};
#ifdef CPEED_CALLGRIND
    if (RUNNING_ON_VALGRIND) {
        reset();
        CALLGRIND_ZERO_STATS;
        CALLGRIND_TOGGLE_COLLECT;
        for (std::size_t k = 0; k < n; ++k) body(k);
        CALLGRIND_TOGGLE_COLLECT;
        const std::string label = std::string(name) + "|" + std::to_string(n);
        CALLGRIND_DUMP_STATS_AT(label.c_str());
        r.mean_ns = 0;
        r.h.record(0);
        return r;
    }
#else
    (void)name;
#endif
    for (int rep = 0; rep < reps; ++rep) {
        reset();
        const std::uint64_t t0 = sys::rdtsc_begin();
        for (std::size_t k = 0; k < n; ++k) body(k);
        r.mean_ns = std::min(r.mean_ns, g_clock.to_ns(static_cast<double>(sys::rdtsc_end() - t0)) / static_cast<double>(n));
    }
    reset();
    std::uint64_t prev = sys::rdtsc();
    for (std::size_t k = 0; k < n; ++k) {
        body(k);
        const std::uint64_t t = sys::rdtsc();
        r.h.record(t - prev);
        prev = t;
    }
    return r;
}

// ---- feed handlers --------------------------------------------------------------

std::string e8(std::int64_t v) {  // Binance prints fixed 8 decimals
    char buf[40];
    std::snprintf(buf, sizeof buf, "%lld.%08lld", static_cast<long long>(v / 100'000'000),
                  static_cast<long long>(v % 100'000'000));
    return buf;
}

void bench_json() {
    if (!wanted("feed")) return;
    // A typical diff-depth message: 10 changed levels per side, Binance's number format.
    std::string b, a;
    for (int k = 0; k < 10; ++k) {
        const std::int64_t kk = k;
        b += std::string(k ? "," : "") + "[\"" + e8((9'700'000 - kk) * 1'000'000) + "\",\"" + e8((1000 + 37 * kk) * 1000) + "\"]";
        a += std::string(k ? "," : "") + "[\"" + e8((9'700'001 + kk) * 1'000'000) + "\",\"" + e8((2000 + 41 * kk) * 1000) + "\"]";
    }
    const std::string depth = R"({"e":"depthUpdate","E":1700000000000,"s":"BTCUSDT","U":157000001,"u":157000020,"b":[)" + b +
                              "],\"a\":[" + a + "]}";
    const std::string trade =
        R"({"e":"trade","E":1700000000000,"s":"BTCUSDT","t":3000000001,"p":"97000.01000000","q":"0.01234000","T":1700000000000,"m":true,"M":true})";
    const bn::Scale sc{1'000'000, 1000};
    bn::DepthUpdate u;
    u.bids.reserve(64);
    u.asks.reserve(64);
    if (!bn::parse_depth_update(depth, sc, u) || u.bids.size() != 10 || u.asks.size() != 10) {
        std::fputs("depth sample does not parse\n", stderr);
        std::exit(1);
    }
    report("Binance depth JSON, 20 levels", measure("Binance depth JSON, 20 levels", 200'000, [] {}, [&](std::size_t) {
               bn::parse_depth_update(depth, sc, u);
               g_sink = static_cast<std::uint64_t>(u.bids.back().qty);
               clobber();
           }),
           "msg");
    bn::Trade t;
    if (!bn::parse_trade(trade, sc, t)) {
        std::fputs("trade sample does not parse\n", stderr);
        std::exit(1);
    }
    report("Binance trade JSON", measure("Binance trade JSON", 500'000, [] {}, [&](std::size_t) {
               bn::parse_trade(trade, sc, t);
               g_sink = static_cast<std::uint64_t>(t.qty);
               clobber();
           }),
           "msg");
    std::int64_t v = 0;
    const std::string dec = "97123.45000000";
    report("Decimal string to integer (\"97123.45000000\")", measure("Decimal string to integer", 2'000'000, [] {}, [&](std::size_t) {
               parse_e8(dec, v);
               g_sink = static_cast<std::uint64_t>(v);
               clobber();
           }));
}

void bench_binary_feed() {
    if (!wanted("feed")) return;
    // In-order stream on two lines, B a few messages behind A (every message twice).
    constexpr std::size_t kN = 1'000'000;
    std::vector<wire::MdPacket> pkts;
    pkts.reserve(kN);
    for (std::size_t k = 0; k < kN / 2; ++k) {
        InputEvent e{};
        e.type = k % 3 ? EventType::MdAdd : EventType::MdReduce;
        e.seq = k + 1;
        e.id = k + 100;
        e.price = 10'000 + static_cast<Price>(k % 7);
        e.qty = 5;
        pkts.push_back(wire::encode_md(e));
    }
    std::vector<std::uint32_t> order;  // A then B, B lagging by 3
    for (std::size_t k = 0; k < kN / 2; ++k) {
        order.push_back(static_cast<std::uint32_t>(k));
        if (k >= 3) order.push_back(static_cast<std::uint32_t>(k - 3));
    }
    auto fh = std::make_unique<FeedHandler>();
    std::uint64_t sum = 0;
    report("Binary feed: decode + A/B arbitration", measure("Binary feed: decode + A/B arbitration", order.size(),
               [&] { fh = std::make_unique<FeedHandler>(); },
               [&](std::size_t k) {
                   const auto& p = pkts[order[k]];
                   fh->on_wire(p.data(), p.size(), [&](const InputEvent& e) { sum += e.qty; });
               }),
           "packet");
    g_sink = sum;
}

// The two-stage prefetch where the library has it; the original single prefetch of the
// order slot otherwise (so this file also builds against older versions for comparison).
// always_inline: a function that only prefetches looks pure to GCC, and calls to it get
// deleted (see the note on MarketBooks::prefetch_message).
template <class B>
[[gnu::always_inline]] inline void itch_prefetch(B& books, const std::byte* m, std::size_t len, bool near) {
    if constexpr (requires { books.prefetch_levels(m, len); }) {
        if (near) books.prefetch_levels(m, len);
        else books.prefetch_message(m, len);
    } else if (!near && len >= 19) {
        books.prefetch(sys::load_be64(m + 11));
    }
}

void bench_itch() {
    if (!wanted("feed")) return;
    itch::SyntheticConfig cfg;
    cfg.messages = 3'000'000;
    cfg.symbols = 2000;
    const std::vector<std::byte> day = itch::SyntheticDay(cfg).generate();
    std::vector<std::pair<std::uint32_t, std::uint16_t>> idx;  // offset, length
    {
        itch::FrameCursor cur(day.data(), day.size());
        const std::byte* m;
        std::size_t len;
        while (cur.next(m, len)) idx.emplace_back(static_cast<std::uint32_t>(m - day.data()), static_cast<std::uint16_t>(len));
    }
    std::unique_ptr<itch::MarketBooks<>> books;
    constexpr std::size_t kAhead = 8;
    report("ITCH 5.0 into full-market books (prefetch 8 + 2)", measure("ITCH 5.0 into full-market books (prefetch 8 + 2)", idx.size(),
               [&] { books = std::make_unique<itch::MarketBooks<>>(1u << 22); },
               [&](std::size_t k) {
                   if (k + kAhead < idx.size()) itch_prefetch(*books, day.data() + idx[k + kAhead].first, idx[k + kAhead].second, false);
                   if (k + 2 < idx.size()) itch_prefetch(*books, day.data() + idx[k + 2].first, idx[k + 2].second, true);
                   itch::dispatch(day.data() + idx[k].first, idx[k].second, *books);
               }, 3),
           "msg");
    g_sink = books->stats().top_changes;
}

// ---- order book -----------------------------------------------------------------

struct BookOp {
    bool add;
    OrderId id;
    Side side;
    Price price;
    Qty qty;
};

std::vector<BookOp> dense_ops(std::size_t n) {
    std::mt19937_64 rng(1);
    std::vector<BookOp> ops;
    std::vector<OrderId> live;
    OrderId next = 0;
    for (std::size_t k = 0; k < n; ++k) {
        if (live.size() < 2000 || rng() % 2) {
            const Side s = rng() % 2 ? Side::Buy : Side::Sell;
            const Price p = s == Side::Buy ? 9990 + static_cast<Price>(rng() % 10) : 10001 + static_cast<Price>(rng() % 10);
            ops.push_back({true, ++next, s, p, static_cast<Qty>(1 + rng() % 50)});
            live.push_back(next);
        } else {
            const std::size_t j = rng() % live.size();
            ops.push_back({false, live[j], Side::Buy, 0, 1000});
            live[j] = live.back();
            live.pop_back();
        }
    }
    return ops;
}

// A thin book: one order per level, levels 20-400 ticks apart, and most cancels hit the
// best level, so the next best must be found far away.
std::vector<BookOp> sparse_ops(std::size_t n) {
    std::mt19937_64 rng(2);
    std::vector<BookOp> ops;
    std::map<Price, OrderId> bids, asks;  // price -> order
    OrderId next = 0;
    auto add = [&](Side s) {
        auto& m = s == Side::Buy ? bids : asks;
        for (;;) {
            const Price p = s == Side::Buy ? 2047 - static_cast<Price>(rng() % 2000) : 2049 + static_cast<Price>(rng() % 2000);
            if (m.count(p)) continue;
            m[p] = ++next;
            ops.push_back({true, next, s, 8000 + p, 1});
            return;
        }
    };
    for (int k = 0; k < 20; ++k) add(Side::Buy), add(Side::Sell);
    while (ops.size() < n) {
        const Side s = rng() % 2 ? Side::Buy : Side::Sell;
        auto& m = s == Side::Buy ? bids : asks;
        if (m.size() < 20 || rng() % 2) {
            add(s);
        } else {
            auto it = rng() % 4 ? (s == Side::Buy ? std::prev(m.end()) : m.begin()) : std::next(m.begin(), static_cast<std::ptrdiff_t>(rng() % m.size()));
            ops.push_back({false, it->second, s, 0, 1});
            m.erase(it);
        }
    }
    return ops;
}

void bench_book() {
    if (!wanted("book")) return;
    for (const bool sparse : {false, true}) {
        const auto ops = sparse ? sparse_ops(1'000'000) : dense_ops(1'000'000);
        auto book = std::make_unique<OrderBook>();
        const char* name = sparse ? "Order book, sparse (best level empties, next far away)" : "Order book add/cancel, ~2k orders near the touch";
        report(name, measure(name, ops.size(), [&] { book->clear(); },
                       [&](std::size_t k) {
                           const BookOp& o = ops[k];
                           if (o.add) book->add(o.id, o.side, o.price, o.qty);
                           else book->reduce(o.id, o.qty);
                           g_sink = static_cast<std::uint64_t>(book->best_bid() + book->best_ask());
                       }));
    }
}

// ---- OMS and risk ---------------------------------------------------------------

void bench_oms() {
    if (!wanted("oms")) return;
    constexpr std::size_t kN = 1'000'000;
    auto oms = std::make_unique<OrderManager>();
    std::mt19937_64 rng(4);
    std::vector<std::uint8_t> kind(kN);
    for (auto& x : kind) x = static_cast<std::uint8_t>(rng() % 3);
    // One cycle = open + ack + (fill | cancel); measured per report applied.
    report("OMS: open + ack + fill or cancel (per cycle)", measure("OMS: open + ack + fill or cancel (per cycle)", kN, [&] { oms = std::make_unique<OrderManager>(); },
               [&](std::size_t k) {
                   const auto inst = static_cast<InstrumentId>(k & 7);
                   const Side s = (k & 8) ? Side::Sell : Side::Buy;
                   const OrderId id = oms->open(inst, s, 10'000, 5);
                   InputEvent e{};
                   e.id = id;
                   e.type = EventType::Ack;
                   e.seq = k;
                   oms->apply(e);
                   if (kind[k]) {
                       e.type = EventType::Fill;
                       e.price = 10'000;
                       e.qty = 5;
                       e.leaves = 0;
                   } else {
                       oms->cancel_sent(inst, s);
                       e.type = EventType::Cancelled;
                   }
                   oms->apply(e);
                   g_sink = static_cast<std::uint64_t>(oms->position(inst));
               }),
           "cycle");
}

// Building the bytes of an order: OUCH Enter Order in its SoupBinTCP frame.
template <class Tpl = int>
void bench_order_encode() {
    constexpr std::size_t kN = 2'000'000;
    ouch::EnterOrder base;
    base.side = 'B';
    base.stock = ouch::text<8>("AAPL");
    base.tif = ouch::kTifIoc;
    base.firm = ouch::text<4>("CPED");
    std::byte payload[ouch::EnterOrder::kLength], pkt[ouch::EnterOrder::kLength + 3];
    report("Order encode: OUCH Enter Order + SoupBinTCP frame, field by field",
           measure("Order encode, field by field", kN, [] {}, [&](std::size_t k) {
               ouch::EnterOrder e = base;
               e.token[0] = 'T';
               std::uint64_t s = k;
               for (int i = 13; i >= 1; --i) {
                   e.token[static_cast<std::size_t>(i)] = static_cast<char>('0' + s % 10);
                   s /= 10;
               }
               e.shares = 100 + static_cast<std::uint32_t>(k & 7);
               e.price = 1'654'500 + static_cast<std::uint32_t>(k & 15);
               e.encode(payload);
               soup::write_packet(pkt, soup::type::UnsequencedData, payload, sizeof payload);
               g_sink = static_cast<std::uint64_t>(pkt[20]);
               clobber();
           }),
           "order");
    if constexpr (requires { ouch::EnterOrderTemplate::kSize; }) {
        ouch::EnterOrderTemplate tpl(base);
        report("Order encode: pre-built frame, patch token/shares/price",
               measure("Order encode, pre-built frame", kN, [] {}, [&](std::size_t k) {
                   const std::byte* p = tpl.fill(k, 100 + static_cast<std::uint32_t>(k & 7), 1'654'500 + static_cast<std::uint32_t>(k & 15));
                   g_sink = static_cast<std::uint64_t>(p[20]);
                   clobber();
               }),
               "order");
    }
}

void bench_risk() {
    if (!wanted("risk")) return;
    RiskLimits lim;
    lim.max_order_qty = 1000;
    lim.max_position = 100'000;
    lim.max_notional = 1'000'000'000'000;
    lim.price_collar = 500;
    lim.max_orders_per_window = 1'000'000'000;
    lim.rate_window = 1'000'000'000;
    constexpr std::size_t kN = 2'000'000;
    std::mt19937_64 rng(5);
    struct Ord {
        Side side;
        Price price;
        Qty qty;
        Qty pos;
    };
    std::vector<Ord> ords(kN);
    for (auto& o : ords)
        o = {rng() % 2 ? Side::Buy : Side::Sell, 10'000 + static_cast<Price>(rng() % 200) - 100, 1 + static_cast<Qty>(rng() % 900),
             static_cast<Qty>(rng() % 2000) - 1000};
    auto risk = std::make_unique<PreTradeRisk>(lim);
    std::uint64_t ok = 0;
    report("Pre-trade risk check (new order)", measure("Pre-trade risk check (new order)", kN, [&] { risk = std::make_unique<PreTradeRisk>(lim); },
               [&](std::size_t k) {
                   const Ord& o = ords[k];
                   const RiskContext c{10'000, o.pos, 0, false, 0, static_cast<Nanos>(k) * 1000, 0, 0, 0};
                   ok += risk->check(o.side, o.price, o.qty, c) == RiskResult::Ok;
               }));
    g_sink = ok;
}

// ---- engine ---------------------------------------------------------------------

void bench_engine() {
    if (!wanted("engine")) return;
    std::vector<InputEvent> events;
    {
        EngineConfig cfg;
        std::deque<InputEvent> in;
        auto md = [&](const InputEvent& m) { in.push_back(m); };
        auto rep = [&](const InputEvent&) {};
        SimExchange ex(cfg.instruments, 7, md, rep);
        for (int s = 0; s < 300'000; ++s) ex.step();
        events.assign(in.begin(), in.end());
    }
    EngineConfig cfg;
    std::uint64_t orders = 0;
    std::unique_ptr<Engine> e;
    report("Engine: market data event -> decision", measure("Engine: market data event -> decision", events.size(), [&] { e = std::make_unique<Engine>(cfg); },
               [&](std::size_t k) { e->on_event(events[k], [&](const OrderRequest& r) { orders += r.qty; }); }),
           "event");
    g_sink = orders;
}

void bench_binance_path() {
    if (!wanted("binance")) return;
    // The Binance adapter end to end: envelope + JSON + book sync + engine + paper fills.
    std::vector<std::string> msgs;
    std::mt19937_64 rng(3);
    Price mid = 9'700'000;
    std::uint64_t id = 1000;
    auto lvl = [](Price p, Qty q) { return "[\"" + e8(p * 1'000'000) + "\",\"" + e8(q * 1000) + "\"]"; };
    std::string snap = "{\"lastUpdateId\":1001,\"bids\":[";  // covers the first update: the book syncs
    for (int k = 1; k <= 50; ++k) snap += std::string(k > 1 ? "," : "") + lvl(mid - k, 1000);
    snap += "],\"asks\":[";
    for (int k = 1; k <= 50; ++k) snap += std::string(k > 1 ? "," : "") + lvl(mid + k, 1000);
    snap += "]}";
    for (int k = 0; k < 100'000; ++k) {
        mid += static_cast<Price>(rng() % 3) - 1;
        std::string bb, aa;
        for (int j = 1; j <= 3; ++j) {
            bb += std::string(j > 1 ? "," : "") + lvl(mid - j, static_cast<Qty>(rng() % 3000) + 1);
            aa += std::string(j > 1 ? "," : "") + lvl(mid + j, static_cast<Qty>(rng() % 3000) + 1);
        }
        msgs.push_back(R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":)" +
                       std::to_string(1'700'000'000'000ll + k * 10) + ",\"s\":\"BTCUSDT\",\"U\":" + std::to_string(id + 1) + ",\"u\":" +
                       std::to_string(id + 1) + ",\"b\":[" + bb + "],\"a\":[" + aa + "]}}");
        ++id;
    }
    bn::Symbol s;
    s.info = {"BTCUSDT", "BTC", "USDT", 1'000'000, 1000};
    s.scale = {s.info.tick_e8, s.info.step_e8};
    s.lower = "btcusdt";
    s.ref_price_e8 = 9'700'000'000'000;
    const EngineConfig bcfg = bn::build_config({s}, {}, StrategyParams{});
    std::unique_ptr<Engine> engine;
    std::unique_ptr<PaperExchange> paper;
    std::unique_ptr<Pipeline<Engine>> pipe;
    std::unique_ptr<bn::Driver<Engine>> d;
    report("Binance message -> book sync -> engine -> paper fill", measure("Binance message -> book sync -> engine -> paper fill", msgs.size() - 1,
               [&] {
                   d.reset();
                   pipe.reset();
                   engine = std::make_unique<Engine>(bcfg);
                   paper = std::make_unique<PaperExchange>(PaperConfig{5'000'000, true});
                   pipe = std::make_unique<Pipeline<Engine>>(*engine, *paper, Pipeline<Engine>::Hooks{nullptr, nullptr, false});
                   d = std::make_unique<bn::Driver<Engine>>(std::vector<bn::Symbol>{s}, *pipe);
                   d->connected(0);
                   d->message(msgs[0], 0);
                   d->snapshot(0, snap, 0);
               },
               [&](std::size_t k) { d->message(msgs[k + 1], 0); }, 3),
           "msg");
    g_sink = engine->stats().new_orders;
}

}  // namespace

int main(int argc, char** argv) {
    int core = -1;
    std::string json;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--core") core = std::stoi(argv[i + 1]);
        else if (a == "--only") g_only = argv[i + 1];
        else if (a == "--json") json = argv[i + 1];
    }
    if (core >= 0) sys::pin_thread(core);
    if (!json.empty()) {
        g_json = std::fopen(json.c_str(), "w");
        if (g_json) std::fputs("{", g_json);
    }
    std::printf("machine: %s\n\n", sys::machine_report().summary().c_str());
    std::printf("| Component | Mean | p50 ns | p99 ns | p99.9 ns | max ns |\n|---|---|---|---|---|---|\n");
    bench_json();
    bench_binary_feed();
    bench_itch();
    bench_book();
    bench_oms();
    if (wanted("oms")) bench_order_encode();
    bench_risk();
    bench_engine();
    bench_binance_path();
    if (g_json) {
        std::fputs("\n}\n", g_json);
        std::fclose(g_json);
    }
    return 0;
}

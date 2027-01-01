// cpeed_exchange: the matching engine (include/cpeed/exchange) under load.
//
//   benchmarks    one row per operation, on books that already hold thousands of orders:
//                 passive add + cancel, a limit order that fills one resting order,
//                 cancel, replace to a new price, a market order that sweeps 16 orders
//                 over 4 levels; then a mixed multi-instrument session (new orders, some
//                 marketable, cancels, replaces) for commands per second, with and
//                 without ITCH market data published, and the same commands through the
//                 textbook design (std::map + std::deque + std::unordered_map) as a baseline
//   --check N     battle test: N mixed commands on 16 books holding 65,536 orders, every
//                 event compared with the reference engine, books compared level by level
//                 and queue by queue, and the engine's ITCH output replayed into CPPeed's
//                 ITCH book builder
//   --session F   write the mixed session's ITCH 5.0 output (BinaryFILE framing) to F,
//                 for cpeed_itch to read back
//
//   cpeed_exchange [--core N] [--json FILE] [--check N] [--session FILE]
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>
#include "cpeed/exchange/itch_out.hpp"
#include "cpeed/exchange/matching_engine.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/sys/cpu.hpp"
#include "cpeed/sys/tsc.hpp"
#include "reference/exchange_diff.hpp"

using namespace cpeed::exchange;
using cpeed::LatencyHistogram;
namespace itch = cpeed::itch;
namespace reference = cpeed::reference;
namespace sys = cpeed::sys;

namespace {

volatile std::uint64_t g_sink;
const sys::TscClock g_clock;
FILE* g_json = nullptr;
bool g_first_json = true;

// One instrument grid for every book: $10.00 to $91.91 in cents (ITCH prices have four
// decimals), the mid at level 4096 ($50.96). Offsets below are in ticks.
constexpr InstrumentSpec kSpec{100'000, 100, 8192};
constexpr int kMid = 4096;
constexpr Price px(int level) { return kSpec.min_price + static_cast<Price>(level) * kSpec.tick; }

void report(const char* name, double mean_ns, const LatencyHistogram& h, const char* unit = "op") {
    const double t = g_clock.ticks_per_ns();
    auto q = [&](double p) { return static_cast<double>(h.percentile(p)) / t; };
    std::printf("| %s | %.1f ns/%s | %.0f | %.0f | %.0f |\n", name, mean_ns, unit, q(50), q(99), q(99.9));
    std::fflush(stdout);
    if (g_json) {
        std::fprintf(g_json, "%s\n  \"%s\": {\"mean_ns\": %.2f, \"p50\": %.0f, \"p99\": %.0f, \"p99_9\": %.0f}",
                     g_first_json ? "" : ",", name, mean_ns, q(50), q(99), q(99.9));
        g_first_json = false;
    }
}

// Resting orders on both sides: `per_side` orders spread over the 64 levels next to the
// mid, `size` each. Returns their ids (bids first).
template <class E>
std::vector<OrderId> populate(E& e, Instrument ins, std::size_t per_side, Qty size) {
    std::vector<OrderId> ids;
    for (std::size_t k = 0; k < per_side; ++k) {
        const int off = static_cast<int>(1 + k % 64);
        ids.push_back(e.submit({ins, Side::Buy, Kind::Limit, Tif::Day, px(kMid - off), size}).id);
        ids.push_back(e.submit({ins, Side::Sell, Kind::Limit, Tif::Day, px(kMid + off), size}).id);
    }
    return ids;
}

// Times `body(k)` for k in [0, n) with one TSC read per operation (the loop overhead is
// included); the mean is over the whole pass.
template <class Body>
double timed(std::size_t n, LatencyHistogram& h, Body&& body) {
    const std::uint64_t t0 = sys::rdtsc_begin();
    std::uint64_t prev = t0;
    for (std::size_t k = 0; k < n; ++k) {
        body(k);
        const std::uint64_t t = sys::rdtsc();
        h.record(t - prev);
        prev = t;
    }
    return g_clock.to_ns(static_cast<double>(sys::rdtsc_end() - t0)) / static_cast<double>(n);
}

void bench_operations() {
    const std::vector<InstrumentSpec> one = {kSpec};
    {  // passive add then cancel, 8,192 orders resting on each side
        MatchingEngine<> e(one, 1 << 16);
        populate(e, 0, 8192, 100);
        LatencyHistogram h;
        const double ns = timed(1'000'000, h, [&](std::size_t k) {
            const Price p = px(kMid - 1 - static_cast<int>(k % 64));
            const Result r = e.submit({0, Side::Buy, Kind::Limit, Tif::Day, p, 10});
            g_sink = e.cancel(r.id);
        });
        report("Add + cancel (passive, 16,384 resting)", ns, h, "pair");
    }
    {  // a buy at the best ask for 1: fills one resting order, nothing rests
        MatchingEngine<> e(one, 1 << 16);
        populate(e, 0, 8192, 1'000'000'000);
        LatencyHistogram h;
        const double ns = timed(1'000'000, h, [&](std::size_t) {
            const Result r = e.submit({0, Side::Buy, Kind::Limit, Tif::Day, px(kMid + 1), 1});
            g_sink = r.filled;
        });
        report("Limit order, one fill", ns, h);
    }
    {  // cancel 65,536 resting orders in random order
        constexpr std::size_t kN = 1 << 15;
        MatchingEngine<> e(one, 1 << 17);
        std::vector<OrderId> ids = populate(e, 0, kN, 100);
        std::shuffle(ids.begin(), ids.end(), std::mt19937_64(7));
        LatencyHistogram h;
        const double ns = timed(ids.size(), h, [&](std::size_t k) { g_sink = e.cancel(ids[k]); });
        report("Cancel (random order, 65,536 resting)", ns, h);
    }
    {  // replace to another passive price on the same side (a new id at the back)
        constexpr std::size_t kN = 1 << 15;
        MatchingEngine<> e(one, 1 << 17);
        std::vector<OrderId> ids = populate(e, 0, kN, 100);
        std::mt19937_64 rng(9);
        std::vector<std::uint32_t> pick(1'000'000);
        for (auto& p : pick) p = static_cast<std::uint32_t>(rng() % ids.size());
        LatencyHistogram h;
        const double ns = timed(pick.size(), h, [&](std::size_t k) {
            const std::uint32_t j = pick[k];
            const int off = static_cast<int>(1 + (k * 7) % 64);
            const Result r = e.replace(ids[j], px(j % 2 == 0 ? kMid - off : kMid + off), 100);
            ids[j] = r.id;
        });
        report("Replace to a new price (65,536 resting)", ns, h);
    }
    {  // a market order for 160 against 16 orders of 10 on 4 levels; refilled untimed
        MatchingEngine<> e(one, 1 << 16);
        for (int k = 0; k < 4096; ++k) {  // bids below the mid, asks from 5 ticks above it
            e.submit({0, Side::Buy, Kind::Limit, Tif::Day, px(kMid - 1 - k % 64), 100});
            e.submit({0, Side::Sell, Kind::Limit, Tif::Day, px(kMid + 5 + k % 64), 100});
        }
        LatencyHistogram h;
        double total = 0;
        constexpr std::size_t kN = 200'000;
        for (std::size_t k = 0; k < kN; ++k) {
            for (int l = 1; l <= 4; ++l)  // the 4 best ask levels, 4 orders of 10 each
                for (int q = 0; q < 4; ++q) e.submit({0, Side::Sell, Kind::Limit, Tif::Day, px(kMid + l), 10});
            const std::uint64_t t0 = sys::rdtsc_begin();
            const Result r = e.submit({0, Side::Buy, Kind::Market, Tif::Ioc, 0, 160});
            const std::uint64_t t1 = sys::rdtsc_end();
            if (r.filled != 160 || e.matches() != 16 * (k + 1)) {
                std::fputs("sweep benchmark: unexpected fills\n", stderr);
                std::exit(1);
            }
            h.record(t1 - t0);
            total += static_cast<double>(t1 - t0);
        }
        report("Market order sweeping 16 orders on 4 levels", g_clock.to_ns(total) / kN, h);
    }
}

// ---- mixed session -----------------------------------------------------------------

struct Cmd {
    reference::Command::Type type;
    Side side;
    Kind kind;
    Tif tif;
    Instrument ins;
    Price price;
    Qty qty;
    std::uint32_t target;  // cancel, replace: the index of the new order it refers to
    std::uint8_t cls = 0;  // for the breakdown: see kClasses
};

constexpr const char* kClasses[] = {"new limit order that rests", "new limit order that trades", "IOC / market order",
                                    "cancel", "cancel of an order already gone", "replace"};

// Runs one command on an engine; ids[j] is the current id of the order new-command j made.
template <class E>
void run_one(E& e, const Cmd& c, std::size_t j, std::vector<OrderId>& ids) {
    switch (c.type) {
        case reference::Command::Type::New: ids[j] = e.submit({c.ins, c.side, c.kind, c.tif, c.price, c.qty}).id; break;
        case reference::Command::Type::Cancel: g_sink = e.cancel(ids[c.target]); break;
        case reference::Command::Type::Replace: {
            const Result r = e.replace(ids[c.target], c.price, c.qty);
            if (r.reject == Reject::None) ids[c.target] = r.id;
            break;
        }
    }
}

// `n` commands on `instruments` books, after `warm` resting orders per book: 55% new limit
// orders around a wandering mid (1 in 8 marketable, 1 in 10 IOC), 5% market orders, 28%
// cancels and 12% replaces. The session is generated by running it, so cancels and
// replaces target orders that are still resting, except 1 in 20 that targets any recent
// order (usually gone: the cancel races a fill, as in real order flow).
std::vector<Cmd> make_session(std::size_t n, Instrument instruments, std::size_t warm, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<Cmd> cmds;
    std::vector<int> mid(instruments, kMid);  // levels
    std::vector<std::uint32_t> news, live;  // new-order command indexes: all, and (maybe) still resting
    std::vector<OrderId> ids;
    MatchingEngine<> sim(std::vector<InstrumentSpec>(instruments, kSpec), 1 << 20);
    auto push = [&](Cmd c) {
        const std::uint64_t m0 = sim.matches();
        const bool target_live = c.type != reference::Command::Type::New && sim.live(ids[c.target]);
        cmds.push_back(c);
        ids.push_back(0);
        run_one(sim, c, cmds.size() - 1, ids);
        Cmd& d = cmds.back();
        if (c.type == reference::Command::Type::New)
            d.cls = c.kind == Kind::Market || c.tif == Tif::Ioc ? 2 : sim.matches() != m0 ? 1 : 0;
        else d.cls = c.type == reference::Command::Type::Cancel ? (target_live ? 3 : 4) : 5;
        if (c.type == reference::Command::Type::New && sim.live(ids.back())) live.push_back(static_cast<std::uint32_t>(cmds.size() - 1));
    };
    auto add_new = [&](Instrument ins, bool passive) {
        Cmd c{reference::Command::Type::New, rng() & 1 ? Side::Sell : Side::Buy, Kind::Limit, Tif::Day, ins, 0, 0, 0};
        const bool marketable = !passive && rng() % 8 == 0;
        const int off = static_cast<int>(1 + rng() % 32);
        c.price = px(c.side == Side::Buy ? (marketable ? mid[ins] + off / 4 : mid[ins] - off) : (marketable ? mid[ins] - off / 4 : mid[ins] + off));
        c.qty = static_cast<Qty>(100 * (1 + rng() % 10));
        if (!passive && rng() % 10 == 0) c.tif = Tif::Ioc;
        news.push_back(static_cast<std::uint32_t>(cmds.size()));
        push(c);
    };
    // a resting order's command index (dropping ones that are gone), or a recent one
    auto target = [&]() -> std::uint32_t {
        if (rng() % 20 == 0 || live.empty()) return news[news.size() - 1 - rng() % std::min<std::size_t>(news.size(), 20'000)];
        for (;;) {
            const std::size_t k = rng() % live.size();
            const std::uint32_t t = live[k];
            if (sim.live(ids[t]) || live.size() == 1) return t;
            live[k] = live.back();
            live.pop_back();
        }
    };
    for (std::size_t k = 0; k < warm; ++k)
        for (Instrument i = 0; i < instruments; ++i) add_new(i, true);
    while (cmds.size() < warm * instruments + n) {
        const Instrument ins = static_cast<Instrument>(rng() % instruments);
        if (rng() % 64 == 0) mid[ins] = std::clamp(mid[ins] + (rng() % 2 ? 1 : -1), 256, 8192 - 256);
        const unsigned a = static_cast<unsigned>(rng() % 100);
        if (a < 55) add_new(ins, false);
        else if (a < 60) {
            push({reference::Command::Type::New, rng() & 1 ? Side::Sell : Side::Buy, Kind::Market, Tif::Ioc, ins, 0,
                  static_cast<Qty>(100 * (1 + rng() % 5)), 0});
        } else {
            const bool cancel = a < 88;
            const std::uint32_t t = target();
            Cmd c{cancel ? reference::Command::Type::Cancel : reference::Command::Type::Replace, cmds[t].side, Kind::Limit,
                  Tif::Day, cmds[t].ins, 0, 0, t};
            if (!cancel) {
                const int off = static_cast<int>(1 + rng() % 32);
                c.price = px(c.side == Side::Buy ? mid[c.ins] - off : mid[c.ins] + off);
                c.qty = static_cast<Qty>(100 * (1 + rng() % 10));
            }
            push(c);
        }
    }
    return cmds;
}

// The same commands through the textbook design: ids assigned in order.
void run_naive(reference::NaiveExchange& n, const Cmd& c, std::size_t j, std::vector<OrderId>& ids, OrderId& next) {
    switch (c.type) {
        case reference::Command::Type::New: {
            Qty left;
            const NewOrder o{c.ins, c.side, c.kind, c.tif, c.price, c.qty};
            g_sink = n.take(o, left).size();
            ids[j] = ++next;
            if (c.kind == Kind::Limit && c.tif == Tif::Day && left) n.rest(c.ins, c.side, c.price, ids[j], left, 0, 0);
            break;
        }
        case reference::Command::Type::Cancel: g_sink = n.cancel(ids[c.target], 0); break;
        case reference::Command::Type::Replace: {
            Instrument i;
            Side s;
            Price p;
            Qty q;
            if (!n.locate(ids[c.target], i, s, p, q)) break;
            n.cancel(ids[c.target], 0);
            Qty left;
            const NewOrder o{i, s, Kind::Limit, Tif::Day, c.price, c.qty};
            g_sink = n.take(o, left).size();
            ids[c.target] = ++next;
            if (left) n.rest(i, s, c.price, ids[c.target], left, 0, 0);
            break;
        }
    }
}

void bench_session(const char* session_file) {
    constexpr Instrument kBooks = 16;
    constexpr std::size_t kWarm = 4096, kN = 4'000'000;
    const std::vector<Cmd> cmds = make_session(kN, kBooks, kWarm, 11);
    const std::size_t w = kWarm * kBooks;
    const std::vector<InstrumentSpec> specs(kBooks, kSpec);
    std::printf("\nMixed session: %zu commands on %u books holding %zu orders (55%% limit, 5%% market, 28%% cancel, 12%% replace)\n\n",
                kN, unsigned(kBooks), w);
    std::puts("| Engine | mean | p50 ns | p99 ns | p99.9 ns |");
    std::puts("|---|---|---|---|---|");
    std::vector<LatencyHistogram> by_class(std::size(kClasses));
    auto session = [&](auto& e, const char* name) {
        std::vector<OrderId> ids(cmds.size());
        constexpr std::uint64_t kOpen = 34'200'000'000'000, kDay = 23'400'000'000'000;  // 9:30, 6.5 hours (ns)
        constexpr bool kStamps = requires { e.sink().timestamp; };
        for (std::size_t j = 0; j < w; ++j) {
            if constexpr (kStamps) e.sink().timestamp = kOpen - 60'000'000'000 + j;  // warm-up: the minute before the open
            run_one(e, cmds[j], j, ids);
        }
        LatencyHistogram h;
        const double ns = timed(kN, h, [&](std::size_t k) {
            if constexpr (kStamps) e.sink().timestamp = kOpen + k * (kDay / kN);  // ITCH time, spread over the day
            run_one(e, cmds[w + k], w + k, ids);
        });
        report(name, ns, h, "cmd");
        std::printf("|   %.2f M commands/s, %llu trades, %zu orders resting at the end | | | | |\n", 1e3 / ns,
                    static_cast<unsigned long long>(e.matches()), e.resting());
        return ns;
    };
    double fast = 0;
    {
        MatchingEngine<> e(specs, 1 << 20);
        fast = session(e, "MatchingEngine, no market data");
    }
    {  // the same run again, each command's time filed under its kind
        MatchingEngine<> e(specs, 1 << 20);
        std::vector<OrderId> ids(cmds.size());
        for (std::size_t j = 0; j < w; ++j) run_one(e, cmds[j], j, ids);
        std::uint64_t prev = sys::rdtsc();
        for (std::size_t j = w; j < cmds.size(); ++j) {
            run_one(e, cmds[j], j, ids);
            const std::uint64_t t = sys::rdtsc();
            by_class[cmds[j].cls].record(t - prev);
            prev = t;
        }
        const double t = g_clock.ticks_per_ns();
        for (std::size_t c = 0; c < by_class.size(); ++c) {
            const auto& h = by_class[c];
            std::printf("|   %s: %.1f%%, p50 %.0f, p99 %.0f | | | | |\n", kClasses[c], 100.0 * static_cast<double>(h.count()) / kN,
                        static_cast<double>(h.percentile(50)) / t, static_cast<double>(h.percentile(99)) / t);
        }
    }
    {
        MatchingEngine<ItchOut> e(specs, 1 << 20);
        // the output buffer is touched before the run, as a publisher's ring would be:
        // otherwise the first write to every page is a page fault inside the timing
        e.sink().out.resize(std::size_t{40} * (cmds.size() + 64));
        e.sink().out.clear();
        e.sink().start(kBooks);
        session(e, "MatchingEngine, publishing ITCH 5.0");
        std::printf("|   %llu ITCH messages, %.1f MB | | | | |\n", static_cast<unsigned long long>(e.sink().messages()),
                    static_cast<double>(e.sink().out.size()) / 1e6);
        if (session_file) {
            FILE* f = std::fopen(session_file, "wb");
            if (!f || std::fwrite(e.sink().out.data(), 1, e.sink().out.size(), f) != e.sink().out.size()) {
                std::fprintf(stderr, "cannot write %s\n", session_file);
                std::exit(1);
            }
            std::fclose(f);
        }
    }
    {
        reference::NaiveExchange n(specs, 1 << 20);
        std::vector<OrderId> ids(cmds.size());
        OrderId next = 0;
        for (std::size_t j = 0; j < w; ++j) run_naive(n, cmds[j], j, ids, next);
        LatencyHistogram h;
        const double ns = timed(kN, h, [&](std::size_t k) { run_naive(n, cmds[w + k], w + k, ids, next); });
        report("Textbook: std::map + std::deque + std::unordered_map", ns, h, "cmd");
        std::printf("|   %.2f M commands/s; the engine is %.1fx faster | | | | |\n", 1e3 / ns, ns / fast);
    }
}

// ---- battle test -------------------------------------------------------------------

int check(std::size_t n) {
    constexpr Instrument kBooks = 16;
    constexpr std::size_t kWarm = 4096;
    const std::vector<Cmd> cmds = make_session(n, kBooks, kWarm, 5);
    const std::vector<InstrumentSpec> specs(kBooks, kSpec);
    reference::ExchangeDiff x(specs, 1 << 17);
    auto books = std::make_unique<itch::MarketBooks<>>(1 << 18, sys::PageMode::Small);
    std::size_t consumed = 0;
    std::vector<OrderId> ids(cmds.size());
    std::uint64_t diff = 0, book_diff = 0, itch_diff = 0;
    const std::size_t w = kWarm * kBooks;
    for (std::size_t j = 0; j < cmds.size(); ++j) {
        const Cmd& c = cmds[j];
        reference::Command rc;
        rc.type = c.type;
        if (c.type == reference::Command::Type::New) {
            rc.order = {c.ins, c.side, c.kind, c.tif, c.price, c.qty, static_cast<std::uint32_t>(j % 97), j};
        } else {
            rc.id = ids[c.target];
            rc.price = c.price;
            rc.qty = c.type == reference::Command::Type::Cancel ? 0 : c.qty;
        }
        const std::size_t before = x.ids.size();
        diff += static_cast<std::uint64_t>(x.apply(rc));
        // the id the command left behind, for later cancels and replaces
        if (x.ids.size() > before) ids[c.type == reference::Command::Type::New ? j : c.target] = x.ids.back();
        if (j + 1 == w) std::printf("  warm-up done: %zu orders resting on %u books\n", x.e.resting(), unsigned(kBooks));
        if ((j + 1) % 20'000 == 0 || j + 1 == cmds.size()) {
            book_diff += !x.same_books(true);
            itch_diff += !x.itch_matches(*books, consumed);
        }
    }
    std::printf("  %zu commands (%zu after warm-up): %llu fills, %llu rests, %llu rejects; %zu orders resting at the end\n",
                cmds.size(), n, static_cast<unsigned long long>(x.fills), static_cast<unsigned long long>(x.rests),
                static_cast<unsigned long long>(x.rejects), x.e.resting());
    std::printf("  differences: %llu in events, %llu in books (checked every 20,000 commands, queue by queue), %llu in the ITCH books\n",
                static_cast<unsigned long long>(diff), static_cast<unsigned long long>(book_diff),
                static_cast<unsigned long long>(itch_diff));
    const bool ok = diff == 0 && book_diff == 0 && itch_diff == 0;
    std::puts(ok ? "battle test passed" : "battle test FAILED");
    return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    int core = -1;
    const char* json = nullptr;
    const char* session_file = nullptr;
    long check_n = -1;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has = i + 1 < argc;
        if (a == "--core" && has) core = std::stoi(argv[++i]);
        else if (a == "--json" && has) json = argv[++i];
        else if (a == "--check" && has) check_n = std::stol(argv[++i]);
        else if (a == "--session" && has) session_file = argv[++i];
        else {
            std::puts("usage: cpeed_exchange [--core N] [--json FILE] [--check N] [--session FILE]");
            return a == "--help" || a == "-h" ? 0 : 2;
        }
    }
    if (core >= 0 && !sys::pin_thread(core)) std::fprintf(stderr, "could not pin to core %d\n", core);
    if (check_n >= 0) {
        std::printf("Battle test: the matching engine against the reference engine\n");
        return check(static_cast<std::size_t>(check_n));
    }
    if (json) {
        g_json = std::fopen(json, "w");
        if (!g_json) {
            std::fprintf(stderr, "cannot write %s\n", json);
            return 1;
        }
    }
    if (g_json) std::fputs("{", g_json);
    std::printf("Matching engine, %s, TSC %.2f GHz\n\n", sys::cpu_model().c_str(), g_clock.ghz());
    std::puts("| Operation | mean | p50 ns | p99 ns | p99.9 ns |");
    std::puts("|---|---|---|---|---|");
    bench_operations();
    bench_session(session_file);
    if (g_json) {
        std::fputs("\n}\n", g_json);
        std::fclose(g_json);
    }
    return 0;
}

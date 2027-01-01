// The matching engine (include/cpeed/exchange) against an obviously correct reference
// (tests/reference/naive_exchange.hpp) on random command streams, and its ITCH output fed
// back through CPPeed's own ITCH book builder.
#include <algorithm>
#include <cstdio>
#include <memory>
#include <random>
#include <tuple>
#include <vector>
#include "reference/exchange_diff.hpp"

using namespace cpeed;
using namespace cpeed::exchange;

static int failures = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            ++failures;                                                   \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);    \
        }                                                                 \
    } while (0)

namespace {

using reference::Command;
using reference::ExchangeDiff;
using Engine = ExchangeDiff::Engine;

void test_against_reference() {
    const std::vector<InstrumentSpec> specs = {{100, 100, 200}, {1, 1, 5000}, {10'000, 500, 64}};
    std::mt19937_64 rng(21);
    int diff = 0, itch_diff = 0;
    std::uint64_t commands = 0, fills = 0, rests = 0, rejects = 0, full = 0, itch_msgs = 0;
    std::size_t max_live = 0;
    for (int trial = 0; trial < 60; ++trial) {
        const bool fill_up = trial % 4 == 0;  // a small book that fills up: few cancels, passive prices
        ExchangeDiff x(specs, fill_up ? 1024 : 4096);
        auto mb = std::make_unique<itch::MarketBooks<>>(1u << 12, sys::PageMode::Small);
        std::size_t consumed = 0;
        std::vector<Price> mid = {10'000, 2'500, 20'000};
        for (int c = 0; c < 8000; ++c, ++commands) {
            const Instrument ins = static_cast<Instrument>(rng() % specs.size());
            const auto& sp = specs[ins];
            if (rng() % 20 == 0) {  // the mid wanders
                const std::int64_t step = (rng() % 2 ? 1 : -1) * std::int64_t(sp.tick) * std::int64_t(1 + rng() % 3);
                const std::int64_t lo = sp.min_price + 5 * sp.tick, hi = sp.min_price + (sp.levels - 5) * sp.tick;
                mid[ins] = static_cast<Price>(std::clamp<std::int64_t>(std::int64_t(mid[ins]) + step, lo, hi));
            }
            auto near = [&](Price centre, std::int64_t spread, const InstrumentSpec& g) {
                std::int64_t p = std::int64_t(centre) + (std::int64_t(rng() % (2 * spread + 1)) - spread) * std::int64_t(g.tick);
                if (rng() % 50 == 0) p += 1;  // off the tick
                if (rng() % 80 == 0) p = std::int64_t(g.min_price) + std::int64_t(g.levels) * g.tick;  // off the grid
                if (rng() % 80 == 0) p = std::int64_t(g.min_price) - g.tick;
                return static_cast<Price>(std::max<std::int64_t>(p, 0));
            };
            auto some_id = [&](OrderId none) {
                if (x.ids.empty()) return none;
                if (rng() % 25 == 0) return OrderId(rng());
                // mostly recent ids (likely live), now and then an old one (likely stale)
                const std::size_t k = rng() % 8 == 0 ? rng() % x.ids.size() : x.ids.size() - 1 - rng() % std::min<std::size_t>(x.ids.size(), 400);
                return x.ids[k];
            };
            Command cmd;
            const int action = static_cast<int>(rng() % 100);
            if (action < (fill_up ? 92 : 62)) {
                NewOrder& o = cmd.order;
                o.instrument = rng() % 100 == 0 ? Instrument(specs.size()) : ins;
                o.side = rng() & 1 ? Side::Sell : Side::Buy;
                o.kind = rng() % 12 == 0 ? Kind::Market : Kind::Limit;
                o.tif = rng() % 7 == 0 ? Tif::Ioc : Tif::Day;
                o.price = near(mid[ins], fill_up ? 60 : 10, sp);
                if (fill_up && o.kind == Kind::Limit && rng() % 4 != 0) {  // passive: below the mid for buys, above for sells
                    const std::int64_t k = 1 + std::int64_t(rng() % 60), t = std::int64_t(sp.tick);
                    o.price = static_cast<Price>(std::max<std::int64_t>(0, std::int64_t(mid[ins]) + (o.side == Side::Buy ? -k : k) * t));
                }
                o.qty = rng() % 60 == 0 ? 0 : static_cast<Qty>(1 + rng() % (rng() % 10 == 0 ? 2000 : 100));
                o.owner = static_cast<std::uint32_t>(rng() % 7);
                o.user_ref = rng();
            } else if (action < 85) {
                cmd.type = Command::Type::Cancel;
                cmd.id = some_id(12345);
                cmd.qty = rng() % 3 == 0 ? static_cast<Qty>(1 + rng() % 30) : 0;
            } else {
                cmd.type = Command::Type::Replace;
                cmd.id = some_id(777);
                Instrument oi;
                Side os;
                Price op = 10'000;
                Qty oq;
                if (!x.n.locate(cmd.id, oi, os, op, oq)) oi = ins;
                cmd.price = near(op, 4, specs[oi]);
                cmd.qty = rng() % 50 == 0 ? 0 : static_cast<Qty>(1 + rng() % 150);
            }
            diff += x.apply(cmd);
            if (!x.same_books(c % 97 == 0)) {
                ++diff;
                std::printf("  books differ: trial %d command %d\n", trial, c);
                break;
            }
            max_live = std::max(max_live, x.e.resting());
            if (c % 500 == 499) itch_diff += !x.itch_matches(*mb, consumed);
        }
        itch_diff += !x.itch_matches(*mb, consumed);
        itch_msgs += x.e.sink().messages();
        fills += x.fills;
        rests += x.rests;
        rejects += x.rejects;
        full += x.book_full;
    }
    std::printf("  %llu commands: %llu fills, %llu orders rested (at most %zu at once), %llu rejects (%llu book full), "
                "%llu ITCH messages; %d differences from the reference, %d from the ITCH books\n",
                (unsigned long long)commands, (unsigned long long)fills, (unsigned long long)rests, max_live,
                (unsigned long long)rejects, (unsigned long long)full, (unsigned long long)itch_msgs, diff, itch_diff);
    CHECK(diff == 0);
    CHECK(itch_diff == 0);
    CHECK(full > 1000 && fills > 100'000);
}

void test_examples() {
    Engine e({InstrumentSpec{100, 100, 1000}}, 1024);
    const auto a = e.submit({0, Side::Sell, Kind::Limit, Tif::Day, 10'100, 5, 1, 11});
    const auto b = e.submit({0, Side::Sell, Kind::Limit, Tif::Day, 10'100, 3, 2, 12});
    const auto c = e.submit({0, Side::Sell, Kind::Limit, Tif::Day, 10'200, 5, 3, 13});
    // A buy for 10 up to 102: A then B at 101 (time priority), then 2 of C at 102.
    e.sink().clear();
    const auto r = e.submit({0, Side::Buy, Kind::Limit, Tif::Day, 10'200, 10, 9, 99});
    CHECK(r.filled == 10 && r.rested == 0 && e.sink().trades.size() == 3);
    CHECK(e.sink().trades[0].maker == a.id && e.sink().trades[1].maker == b.id && e.sink().trades[2].maker == c.id);
    CHECK(e.sink().trades[2].qty == 2 && e.sink().trades[2].maker_leaves == 3 && e.sink().trades[2].maker_user_ref == 13);
    CHECK(!e.live(a.id) && !e.live(b.id) && e.open_qty(c.id) == 3 && e.best_ask(0) == 10'200);
    // A partial cancel keeps priority; a replace does not.
    const auto d = e.submit({0, Side::Sell, Kind::Limit, Tif::Day, 10'200, 4, 4, 14});
    CHECK(e.cancel(c.id, 1) == 1 && e.open_qty(c.id) == 2);
    std::vector<OrderId> q;
    e.for_each_at(0, Side::Sell, 10'200, [&](OrderId id, Qty) { q.push_back(id); });
    CHECK(q.size() == 2 && q[0] == c.id && q[1] == d.id);
    const auto c2 = e.replace(c.id, 10'200, 2);
    q.clear();
    e.for_each_at(0, Side::Sell, 10'200, [&](OrderId id, Qty) { q.push_back(id); });
    CHECK(c2.id != c.id && !e.live(c.id) && q.size() == 2 && q[0] == d.id && q[1] == c2.id);
    // Market order: takes everything, the rest expires.
    const auto m = e.submit({0, Side::Buy, Kind::Market, Tif::Ioc, 0, 100});
    CHECK(m.filled == 6 && m.expired == 94 && !e.has_ask(0) && e.resting() == 0);
    // Rejects: off the tick, off the grid, zero size, unknown instrument, stale id.
    CHECK(e.submit({0, Side::Buy, Kind::Limit, Tif::Day, 10'150, 1}).reject == Reject::BadPrice);
    CHECK(e.submit({0, Side::Buy, Kind::Limit, Tif::Day, 100 + 1000 * 100, 1}).reject == Reject::BadPrice);
    CHECK(e.submit({0, Side::Buy, Kind::Limit, Tif::Day, 10'000, 0}).reject == Reject::BadQuantity);
    CHECK(e.submit({1, Side::Buy, Kind::Limit, Tif::Day, 10'000, 1}).reject == Reject::UnknownInstrument);
    CHECK(e.cancel(a.id) == 0 && e.replace(a.id, 10'000, 1).reject == Reject::UnknownOrder);
    // Slots are reused with a new generation: an old id never matches a new order.
    const auto x = e.submit({0, Side::Buy, Kind::Limit, Tif::Day, 10'000, 1});
    CHECK(x.id != a.id && x.id != b.id && e.live(x.id));
    // Ids stay below 2^47 (they are ITCH order references).
    CHECK(x.id < (std::uint64_t{1} << 47));
}

// A book spread over the whole grid: the two-level bitmap finds the next level across
// empty words and empty summary words, on both sides.
void test_sparse_levels() {
    Engine e({InstrumentSpec{1, 1, 1u << 20}}, 1024);
    const std::vector<Price> asks = {1, 64, 65, 4095, 4096, 4097, 262'143, 700'000, (1u << 20)};
    for (Price p : asks) e.submit({0, Side::Sell, Kind::Limit, Tif::Day, p, 1});
    std::vector<Price> seen;
    for (std::size_t k = 0; k < asks.size(); ++k) {
        seen.push_back(e.best_ask(0));
        e.submit({0, Side::Buy, Kind::Limit, Tif::Ioc, 1u << 20, 1});
    }
    CHECK(seen == asks && !e.has_ask(0));
    for (Price p : asks) e.submit({0, Side::Buy, Kind::Limit, Tif::Day, p, 1});
    seen.clear();
    for (std::size_t k = 0; k < asks.size(); ++k) {
        seen.push_back(e.best_bid(0));
        e.submit({0, Side::Sell, Kind::Market, Tif::Ioc, 0, 1});
    }
    CHECK(std::equal(seen.begin(), seen.end(), asks.rbegin()) && !e.has_bid(0));
}

}  // namespace

int main() {
    test_examples();
    test_sparse_levels();
    test_against_reference();
    if (failures) {
        std::printf("%d exchange test(s) FAILED\n", failures);
        return 1;
    }
    std::puts("exchange tests passed: the matching engine matches the reference, and its ITCH rebuilds its books");
    return 0;
}

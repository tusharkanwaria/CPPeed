// Every hot-path rewrite against the code it replaced (tests/reference/*_v1.hpp, kept
// verbatim): the optimised parsers, risk check and feed handler must give exactly the
// same answers on millions of random, mutated and edge-case inputs. The direct-mapped
// ITCH order table is checked the same way against the hash table it replaced (still in
// the library: it is the side table), and the SIMD price ladder against the one it
// replaced. (The crypto order book is checked against a model
// in test_main.cpp; whole-system decisions in scripts/same_decisions.sh.)
#include <algorithm>
#include <cstdio>
#include <memory>
#include <random>
#include <tuple>
#include <string>
#include <vector>
#include "cpeed/binance/messages.hpp"
#include "cpeed/decimal.hpp"
#include "cpeed/feed_handler.hpp"
#include "cpeed/itch/book.hpp"
#include "cpeed/risk.hpp"
#include "reference/engine_v1.hpp"
#include "reference/itch_ladder_v1.hpp"
#include "reference/parsers_v1.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;
namespace ref = cpeed::reference;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

std::string e8(std::int64_t v) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%lld.%08lld", static_cast<long long>(v / 100'000'000), static_cast<long long>(v % 100'000'000));
    return buf;
}

void test_decimal() {
    const char* edge[] = {"97123.45000000", "0.01234000", "0", "-0", "5.", "-.5", ".5", ".", "", "-", "1.2.3", "5e3",
                          "92233720368", "92233720368.54775807", "92233720368.54775808", "92233720369",
                          "000000000000000000000000001.5", "1.000000001", "1.000000010", "1.00000000000", "+5", " 5",
                          "5 ", "12345678.12345678", "123456789.12345678", "0.00000000", "1.1234567", "1.123456789"};
    int diff = 0;
    for (const char* c : edge) {
        std::int64_t a = 0, b = 0;
        const bool x = parse_e8(c, a), y = ref::parse_e8_v1(c, b);
        if (x != y || (x && a != b)) {
            std::printf("  decimal differs on \"%s\"\n", c);
            ++diff;
        }
    }
    std::mt19937_64 rng(1);
    const char alphabet[] = "0123456789.-00000099\"";
    for (int it = 0; it < 2'000'000; ++it) {
        std::string s;
        if (rng() % 2) {  // the exchange shape, sometimes damaged
            const int n = 1 + static_cast<int>(rng() % 12);
            for (int k = 0; k < n; ++k) s += static_cast<char>('0' + rng() % 10);
            s += '.';
            for (int k = 0; k < 8; ++k) s += static_cast<char>('0' + rng() % 10);
            if (rng() % 4 == 0) s[rng() % s.size()] = alphabet[rng() % (sizeof alphabet - 1)];
        } else {
            const int n = static_cast<int>(rng() % 24);
            for (int k = 0; k < n; ++k) s += alphabet[rng() % (sizeof alphabet - 1)];
        }
        // Also through parse_e8_fixed with readable bytes before the string.
        const std::string padded = "\"\"\"\"\"\"\"\"" + s;
        const std::string_view v(padded.data() + 8, s.size());
        std::int64_t a = 0, b = 0, c = 0;
        const bool x = parse_e8(s, a), y = ref::parse_e8_v1(s, b), z = parse_e8_fixed(v, padded.data(), c);
        if (x != y || (x && a != b) || z != y || (z && c != b)) ++diff;
    }
    CHECK(diff == 0);
}

std::string depth_message(std::mt19937_64& rng, int levels) {
    std::string b, a;
    for (int k = 0; k < levels; ++k) {
        const std::int64_t kk = k;
        b += std::string(k ? "," : "") + "[\"" + e8((9'700'000 - kk) * 1'000'000) + "\",\"" +
             e8(static_cast<std::int64_t>(rng() % 5000) * 1000) + "\"]";
        a += std::string(k ? "," : "") + "[\"" + e8((9'700'001 + kk) * 1'000'000) + "\",\"" +
             e8(static_cast<std::int64_t>(rng() % 5000) * 1000) + "\"]";
    }
    return R"({"e":"depthUpdate","E":1700000000000,"s":"BTCUSDT","U":)" + std::to_string(1000 + rng() % 100) +
           ",\"u\":" + std::to_string(1100 + rng() % 100) + ",\"b\":[" + b + "],\"a\":[" + a + "]}";
}

bool same(const bn::DepthUpdate& x, const bn::DepthUpdate& y) {
    if (x.first_id != y.first_id || x.last_id != y.last_id || x.event_ns != y.event_ns || x.bids.size() != y.bids.size() ||
        x.asks.size() != y.asks.size())
        return false;
    for (std::size_t k = 0; k < x.bids.size(); ++k)
        if (x.bids[k].price != y.bids[k].price || x.bids[k].qty != y.bids[k].qty) return false;
    for (std::size_t k = 0; k < x.asks.size(); ++k)
        if (x.asks[k].price != y.asks[k].price || x.asks[k].qty != y.asks[k].qty) return false;
    return true;
}

void test_messages() {
    std::mt19937_64 rng(2);
    const bn::Scale sc{1'000'000, 1000}, odd{3, 7}, unit{1, 1};
    int diff = 0, accepted = 0;
    const char noise[] = " ,:[]{}\"0123456789.-eEtrufalsn\\";
    for (int it = 0; it < 200'000; ++it) {
        std::string m = depth_message(rng, static_cast<int>(rng() % 8));
        // Damage some: a byte, a deletion, an insertion, whitespace, reordered keys.
        switch (rng() % 6) {
            case 0: m[rng() % m.size()] = noise[rng() % (sizeof noise - 1)]; break;
            case 1: m.erase(rng() % m.size(), 1 + rng() % 3); break;
            case 2: m.insert(rng() % m.size(), 1, noise[rng() % (sizeof noise - 1)]); break;
            case 3: m.insert(m.find(",\"U\""), " "); break;
            case 4: {
                const auto s = m.find(",\"s\":");
                m.erase(s, m.find(",\"U\"") - s);
                break;
            }
            default: break;
        }
        for (const bn::Scale* s : {&sc, &odd, &unit}) {
            bn::DepthUpdate x, y;
            const bool a = bn::parse_depth_update(m, *s, x), b = ref::parse_depth_update_v1(m, *s, y);
            if (a != b || (a && !same(x, y))) {
                if (diff < 3) std::printf("  depth differs: %s\n", m.c_str());
                ++diff;
            }
            accepted += a;
        }
    }
    CHECK(diff == 0);
    CHECK(accepted > 100'000);  // most variants are valid: the comparison is not vacuous

    diff = accepted = 0;
    for (int it = 0; it < 200'000; ++it) {
        std::string m = R"({"e":"trade","E":1700000000000,"s":"BTCUSDT","t":)" + std::to_string(rng() % 1'000'000'000) +
                        R"(,"p":")" + e8(static_cast<std::int64_t>(rng() % 10'000'000) * 1'000'000) + R"(","q":")" +
                        e8(static_cast<std::int64_t>(rng() % 100'000) * 1000) + R"(","T":1700000000001,"m":)" +
                        (rng() % 2 ? "true" : "false") + (rng() % 2 ? R"(,"M":true})" : "}");
        if (rng() % 3 == 0) m[rng() % m.size()] = noise[rng() % (sizeof noise - 1)];
        bn::Trade x{}, y{};
        const bool a = bn::parse_trade(m, sc, x), b = ref::parse_trade_v1(m, sc, y);
        if (a != b || (a && (x.id != y.id || x.price != y.price || x.qty != y.qty || x.buyer_is_maker != y.buyer_is_maker ||
                             x.event_ns != y.event_ns || x.trade_ns != y.trade_ns))) {
            if (diff < 3) std::printf("  trade differs: %s\n", m.c_str());
            ++diff;
        }
        accepted += a;
    }
    CHECK(diff == 0);
    CHECK(accepted > 100'000);

    // Exact division against % and /.
    for (std::int64_t d : {1LL, 2LL, 3LL, 7LL, 10LL, 1000LL, 1'000'000LL, 99'999'989LL, 1LL << 40, (1LL << 62) + 1}) {
        const bn::ExactDivider div(d);
        for (int it = 0; it < 200'000; ++it) {
            std::int64_t v = static_cast<std::int64_t>(rng() >> 1);
            if (it % 3 == 0) v = (v / d) * d;  // divisible
            if (it % 7 == 0) v = -v;
            std::int64_t q = 0;
            const bool ok = div.exact(v, q);
            const bool want = v >= 0 && v % d == 0;
            if (ok != want || (ok && q != v / d)) ++diff;
        }
    }
    CHECK(diff == 0);
}

void test_risk() {
    std::mt19937_64 rng(3);
    int diff = 0;
    std::array<int, static_cast<std::size_t>(RiskResult::kCount)> seen{};
    for (int trial = 0; trial < 200; ++trial) {
        RiskLimits l;
        l.max_order_qty = 1 + static_cast<Qty>(rng() % 1000);
        l.max_position = 1 + static_cast<Qty>(rng() % 5000);
        l.price_collar = static_cast<Price>(rng() % 100);
        l.max_notional = trial % 10 == 0 ? INT64_MAX : static_cast<std::int64_t>(rng() % 5'000'000);
        l.max_orders_per_window = 1 + static_cast<std::uint32_t>(rng() % 50);
        l.rate_window = 1000 + rng() % 100'000;
        PreTradeRisk now(l);
        ref::PreTradeRiskV1 old(l);
        Nanos t = 0;
        for (int k = 0; k < 5000; ++k) {
            if (k == 4000 && trial % 3 == 0) now.kill(), old.kill();
            t += rng() % 3000;
            const Side side = rng() % 2 ? Side::Buy : Side::Sell;
            const Price price = rng() % 50 == 0 ? static_cast<Price>(rng() % 3) - 1
                              : rng() % 97 == 0 ? INT64_MAX / 3
                                                : 10'000 + static_cast<Price>(rng() % 300) - 150;
            const Qty qty = rng() % 40 == 0 ? static_cast<Qty>(rng() % 3) - 1
                          : rng() % 89 == 0 ? INT64_MAX / 2
                                            : 1 + static_cast<Qty>(rng() % 1200);
            RiskContext c{10'000,
                          static_cast<Qty>(rng() % 6000) - 3000,
                          static_cast<Qty>(rng() % 500),
                          rng() % 3 == 0,
                          10'000 + static_cast<Price>(rng() % 200) - 100,
                          t,
                          rng() % 4 == 0 ? 1 + static_cast<Qty>(rng() % 500) : 0,
                          rng() % 4 == 0 ? 1 + static_cast<Qty>(rng() % 3000) : 0,
                          rng() % 4 == 0 ? static_cast<Price>(rng() % 200) : 0};
            const RiskResult a = now.check(side, price, qty, c), b = old.check(side, price, qty, c);
            if (a != b) ++diff;
            ++seen[static_cast<std::size_t>(a)];
        }
    }
    CHECK(diff == 0);
    for (int r = 0; r < static_cast<int>(RiskResult::kCount); ++r) CHECK(seen[static_cast<std::size_t>(r)] > 0);  // every outcome exercised
}

void test_feed_handler() {
    std::mt19937_64 rng(4);
    int diff = 0;
    for (int trial = 0; trial < 300; ++trial) {
        std::vector<wire::MdPacket> stream;
        for (std::uint64_t s = 1; s <= 3000; ++s) {
            InputEvent e{};
            e.type = s % 3 ? EventType::MdAdd : EventType::MdReduce;
            e.seq = s;
            e.id = s + 10;
            e.qty = static_cast<Qty>(s % 17);
            stream.push_back(wire::encode_md(e));
        }
        // Two lines, each reordered a little, with drops, duplicates and garbage.
        std::vector<wire::MdPacket> arrivals;
        for (std::size_t k = 0; k < stream.size(); ++k)
            for (int line = 0; line < 2; ++line) {
                if (rng() % 100 < static_cast<std::uint64_t>(trial % 5)) continue;
                arrivals.push_back(stream[k]);
                if (rng() % 200 == 0) arrivals.push_back(stream[k]);
                if (rng() % 300 == 0) {
                    auto bad = stream[k];
                    bad[0] = std::byte{'Z'};
                    arrivals.push_back(bad);
                }
            }
        for (std::size_t k = 0; k + 1 < arrivals.size(); ++k)
            if (rng() % 10 == 0) std::swap(arrivals[k], arrivals[k + 1 + rng() % std::min<std::size_t>(6, arrivals.size() - k - 1)]);
        FeedHandler now;
        ref::FeedHandlerV1 old;
        std::vector<std::uint64_t> a, b;
        for (const auto& p : arrivals) {
            now.on_wire(p.data(), p.size(), [&](const InputEvent& e) { a.push_back(e.type == EventType::FeedStale ? 0 : e.seq); });
            old.on_wire(p.data(), p.size(), [&](const InputEvent& e) { b.push_back(e.type == EventType::FeedStale ? 0 : e.seq); });
            if (now.stale() && rng() % 50 == 0) {  // recover from a snapshot now and then
                const std::uint64_t to = a.empty() ? 0 : a.back();
                now.recovered(to);
                old.recovered(to);
            }
        }
        const auto& x = now.stats();
        const auto& y = old.stats();
        if (a != b || x.delivered != y.delivered || x.duplicates != y.duplicates || x.gaps != y.gaps || x.malformed != y.malformed)
            ++diff;
    }
    CHECK(diff == 0);
}

}  // namespace


namespace {

// Reference numbers drawn the ways a feed (or garbage) can produce them.
struct RefSource {
    RefSource(std::mt19937_64& r, int m) : rng(r), mode(m) {}
    std::mt19937_64& rng;
    int mode;
    std::uint64_t next = 1000;
    std::vector<std::uint64_t> recent;

    std::uint64_t fresh() {
        switch (mode) {
            case 0: return next++;                                  // NASDAQ: increasing
            case 1: return next += 1 + rng() % 3;                    // increasing with gaps
            case 2: return rng() % 4096;                             // small range: collisions, out of order
            case 3: return (rng() % 2) ? next++ : next - rng() % 5000;  // mostly increasing, some late
            default: {
                const std::uint64_t edge[] = {0, 1, OrderKeyMaxRef() - 1, OrderKeyMaxRef(), OrderKeyMaxRef() + 1, ~0ull,
                                              ~0ull - 1, 1ull << 47, (1ull << 47) - 2};
                return (rng() % 4) ? rng() % 100000 : edge[rng() % 9];
            }
        }
    }
    static std::uint64_t OrderKeyMaxRef() { return itch::OrderKey::kRefMask - 1; }
    std::uint64_t existing_or_not() {
        if (!recent.empty() && rng() % 8) return recent[rng() % recent.size()];
        return fresh();
    }
    void remember(std::uint64_t r) {
        if (recent.size() < 20000) recent.push_back(r);
        else recent[rng() % recent.size()] = r;
    }
};

template <class T>
std::vector<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> contents(const T& t) {
    std::vector<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> v;
    t.for_each([&](const itch::OrderSlot& s) { v.emplace_back(s.key, s.price, s.shares); });
    std::sort(v.begin(), v.end());
    return v;
}

void test_order_table() {
    std::mt19937_64 rng(11);
    int diff = 0;
    std::uint64_t moved = 0, inserted = 0;
    for (int trial = 0; trial < 400; ++trial) {
        const std::size_t cap = std::size_t{16} << (trial % 9);  // 16 .. 4096 slots: plenty of laps
        itch::OrderTable direct(cap, sys::PageMode::Small);
        itch::HashOrderTable hash(64, sys::PageMode::Small);
        RefSource refs(rng, trial % 5);
        for (int op = 0; op < 4000; ++op) {
            const std::uint64_t r = refs.existing_or_not();
            switch (rng() % 4) {
                case 0:
                case 1: {
                    const auto loc = static_cast<std::uint16_t>(rng());
                    const bool sell = rng() & 1;
                    const auto px = static_cast<std::uint32_t>(rng()), sh = static_cast<std::uint32_t>(rng() % 1000 + 1);
                    const bool a = direct.insert(r, loc, sell, px, sh), b = hash.insert(r, loc, sell, px, sh);
                    diff += a != b;
                    inserted += a;
                    if (a) refs.remember(r);
                    break;
                }
                case 2: {  // erase
                    auto* a = direct.find(r);
                    auto* b = hash.find(r);
                    diff += (a == nullptr) != (b == nullptr);
                    if (a && b) {
                        diff += a->key != b->key || a->price != b->price || a->shares != b->shares;
                        direct.erase(a);
                        hash.erase(b);
                    }
                    break;
                }
                default: {  // modify in place
                    auto* a = direct.find(r);
                    auto* b = hash.find(r);
                    diff += (a == nullptr) != (b == nullptr);
                    if (a && b) {
                        diff += a->key != b->key || a->price != b->price || a->shares != b->shares;
                        a->shares = b->shares = static_cast<std::uint32_t>(rng());
                    }
                }
            }
            diff += direct.size() != hash.size();
        }
        diff += contents(direct) != contents(hash);
        moved += direct.moved_aside();
    }
    std::printf("  order table: %llu inserts, %llu moved to the side table, %d differences\n",
                static_cast<unsigned long long>(inserted), static_cast<unsigned long long>(moved), diff);
    CHECK(diff == 0);
    CHECK(moved > 10'000);  // the side table is exercised, not just the window
}

// Records every callback, in order.
struct Recorder {
    std::vector<std::uint64_t>* out;
    void on_top(std::uint16_t loc, const itch::Book& b, std::uint64_t ts) {
        out->insert(out->end(), {1, loc, ts, b.bids.empty() ? 0 : b.bids.best().price, b.asks.empty() ? 0 : b.asks.best().price,
                                 b.bids.empty() ? 0 : b.bids.best().shares, b.asks.empty() ? 0 : b.asks.best().shares});
    }
    void on_trade(std::uint16_t loc, const itch::Book&, std::uint32_t px, std::uint64_t sh, char side, std::uint64_t ts) {
        out->insert(out->end(), {2, loc, px, sh, static_cast<std::uint64_t>(side), ts});
    }
};

template <class B>
std::vector<std::uint64_t> book_state(const B& b, std::uint16_t locates) {
    std::vector<std::uint64_t> v;
    for (std::uint16_t loc = 0; loc < locates; ++loc) {
        const itch::Book& k = b.book(loc);
        for (std::size_t i = 0; i < k.bids.depth(); ++i) v.insert(v.end(), {loc, 0, k.bids.level(i).price, k.bids.level(i).orders, k.bids.level(i).shares});
        for (std::size_t i = 0; i < k.asks.depth(); ++i) v.insert(v.end(), {loc, 1, k.asks.level(i).price, k.asks.level(i).orders, k.asks.level(i).shares});
        v.insert(v.end(), {k.volume, k.notional, k.trades, k.last_price});
    }
    const auto& s = b.stats();
    v.insert(v.end(), {s.unknown_ref, s.duplicate_ref, s.over_execution, s.missing_level, s.crossed_updates, s.top_changes});
    return v;
}

void test_itch_books() {
    std::mt19937_64 rng(12);
    int diff = 0;
    std::uint64_t events = 0;
    for (int trial = 0; trial < 120; ++trial) {
        std::vector<std::uint64_t> ea, eb;
        auto a = std::make_unique<itch::MarketBooks<Recorder, itch::OrderTable>>(std::size_t{16} << (trial % 8), sys::PageMode::Small, Recorder{&ea});
        auto b = std::make_unique<itch::MarketBooks<Recorder, itch::HashOrderTable>>(64, sys::PageMode::Small, Recorder{&eb});
        RefSource refs(rng, trial % 5);
        constexpr std::uint16_t kLocs = 8;
        std::uint64_t ts = 0;
        auto both = [&](const auto& m) {
            a->on(m);
            b->on(m);
        };
        for (int op = 0; op < 5000; ++op) {
            ts += rng() % 1000;
            const auto loc = static_cast<std::uint16_t>(rng() % kLocs);
            const auto px = static_cast<std::uint32_t>(10000 + rng() % 40 * 100);
            const auto sh = static_cast<std::uint32_t>(rng() % 500 + (rng() % 50 == 0 ? 0 : 1));
            switch (rng() % 9) {
                case 0:
                case 1:
                case 2: {
                    itch::AddOrder m{};
                    m.locate = loc;
                    m.timestamp = ts;
                    m.ref = refs.fresh();
                    m.side = (rng() & 1) ? 'S' : 'B';
                    m.shares = sh;
                    m.price = px;
                    both(m);
                    refs.remember(m.ref);
                    break;
                }
                case 3: {
                    itch::OrderExecuted m{};
                    m.timestamp = ts;
                    m.ref = refs.existing_or_not();
                    m.shares = sh;
                    both(m);
                    break;
                }
                case 4: {
                    itch::OrderExecutedWithPrice m{};
                    m.timestamp = ts;
                    m.ref = refs.existing_or_not();
                    m.shares = sh;
                    m.price = px;
                    m.printable = (rng() & 1) ? 'Y' : 'N';
                    both(m);
                    break;
                }
                case 5: {
                    itch::OrderCancel m{};
                    m.timestamp = ts;
                    m.ref = refs.existing_or_not();
                    m.shares = sh;
                    both(m);
                    break;
                }
                case 6: {
                    itch::OrderDelete m{};
                    m.timestamp = ts;
                    m.ref = refs.existing_or_not();
                    both(m);
                    break;
                }
                case 7: {
                    itch::OrderReplace m{};
                    m.timestamp = ts;
                    m.old_ref = refs.existing_or_not();
                    m.new_ref = (rng() % 10) ? refs.fresh() : refs.existing_or_not();
                    m.shares = sh;
                    m.price = px;
                    both(m);
                    refs.remember(m.new_ref);
                    break;
                }
                default: {
                    itch::Trade m{};
                    m.locate = loc;
                    m.timestamp = ts;
                    m.shares = sh;
                    m.price = px;
                    m.side = 'B';
                    both(m);
                }
            }
        }
        diff += ea != eb;
        diff += book_state(*a, kLocs) != book_state(*b, kLocs);
        diff += contents(a->orders()) != contents(b->orders());
        events += ea.size();
    }
    std::printf("  ITCH books, direct-mapped vs hash order table: %llu callback values compared, %d differences\n",
                static_cast<unsigned long long>(events), diff);
    CHECK(diff == 0);
}

// The SIMD-searched ladder against the scalar one it replaced, on both sides: the same
// answer from every add and remove, and the same levels after each operation.
template <bool Bid>
int ladder_differences(std::mt19937_64& rng, std::uint64_t& ops) {
    int diff = 0;
    for (int trial = 0; trial < 300; ++trial) {
        itch::Ladder<Bid> a;
        reference::LadderV1<Bid> b;
        if (trial % 3 == 0) {
            a.reserve(64);
            b.reserve(64);
        }
        // Price ranges from a handful of levels to thousands; extremes included.
        const std::uint32_t spread = 1u + static_cast<std::uint32_t>(rng() % (trial % 4 == 0 ? 5000 : 60));
        const std::uint32_t base = trial % 7 == 0 ? 0u : (trial % 11 == 0 ? 0xFFFFFFFFu - spread : 100'000u);
        std::vector<std::uint32_t> prices;
        for (int op = 0; op < 3000; ++op, ++ops) {
            const std::uint32_t px = base + static_cast<std::uint32_t>(rng() % spread);
            const auto sh = static_cast<std::uint32_t>(1 + rng() % 500);
            if (prices.empty() || rng() % 2) {
                diff += a.add(px, sh) != b.add(px, sh);
                prices.push_back(px);
            } else {
                const std::size_t k = rng() % prices.size();
                const std::uint32_t p = rng() % 8 ? prices[k] : px;  // sometimes a price with no level
                const bool gone = rng() % 3 != 0;
                diff += a.remove(p, 1, gone) != b.remove(p, 1, gone);
                if (rng() % 2) {
                    prices[k] = prices.back();
                    prices.pop_back();
                }
            }
            if (a.depth() != b.depth()) {
                ++diff;
                break;
            }
            if (op % 37 == 0)
                for (std::size_t k = 0; k < a.depth(); ++k)
                    diff += a.level(k).price != b.level(k).price || a.level(k).orders != b.level(k).orders ||
                            a.level(k).shares != b.level(k).shares;
        }
    }
    return diff;
}

void test_itch_ladder() {
    std::mt19937_64 rng(13);
    std::uint64_t ops = 0;
    const int diff = ladder_differences<true>(rng, ops) + ladder_differences<false>(rng, ops);
    std::printf("  ITCH price ladder, SIMD vs scalar search: %llu operations, %d differences\n",
                static_cast<unsigned long long>(ops), diff);
    CHECK(diff == 0);
}

}  // namespace

int main() {
    test_decimal();
    test_messages();
    test_risk();
    test_feed_handler();
    test_order_table();
    test_itch_books();
    test_itch_ladder();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("equivalence tests passed: fast parsers, risk check, feed handler, order table and price ladder match the code they replaced");
    return 0;
}

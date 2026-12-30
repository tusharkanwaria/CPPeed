// Every hot-path rewrite against the code it replaced (tests/reference/*_v1.hpp, kept
// verbatim): the optimised parsers, risk check and feed handler must give exactly the
// same answers on millions of random, mutated and edge-case inputs. (The order book is
// checked against a model in test_main.cpp; whole-system decisions in
// scripts/same_decisions.sh.)
#include <cstdio>
#include <random>
#include <string>
#include <vector>
#include "cpeed/binance/messages.hpp"
#include "cpeed/decimal.hpp"
#include "cpeed/feed_handler.hpp"
#include "cpeed/risk.hpp"
#include "reference/engine_v1.hpp"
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

int main() {
    test_decimal();
    test_messages();
    test_risk();
    test_feed_handler();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("equivalence tests passed: fast parsers, risk check and feed handler match the code they replaced");
    return 0;
}

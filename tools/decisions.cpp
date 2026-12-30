// Prints a fingerprint of every decision the system makes on fixed inputs: order hashes,
// PnL and counters from full simulated sessions, from every strategy driven through the
// Binance adapter and paper exchange, and the state of full-market ITCH books. Built
// against two versions of the code, the outputs must be identical: that is how the
// latency work shows it changed no behaviour (`scripts/same_decisions.sh`).
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>
#include "cpeed/binance/driver.hpp"
#include "cpeed/engine.hpp"
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/itch/synthetic.hpp"
#include "cpeed/paper_exchange.hpp"
#include "cpeed/pipeline.hpp"
#include "cpeed/session.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;

namespace {

std::string e8(std::int64_t v) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%lld.%08lld", static_cast<long long>(v / 100'000'000), static_cast<long long>(v % 100'000'000));
    return buf;
}

void sessions() {
    for (std::uint64_t seed : {1, 2, 3, 4, 5}) {
        SessionOptions o;
        o.seed = seed;
        o.steps = 150'000;
        o.loss = seed % 2 ? 0.002 : 0.0;
        if (seed == 3) o.kill_at = 100'000;
        const SessionResult r = run_session(o);
        std::printf("session seed %llu: hash %016llx pnl %lld events %llu orders %llu cancels %llu fills %llu risk-rejects %llu "
                    "book-errors %llu gaps %llu killed %d\n",
                    static_cast<unsigned long long>(seed), static_cast<unsigned long long>(r.order_hash),
                    static_cast<long long>(r.pnl), static_cast<unsigned long long>(r.engine.events),
                    static_cast<unsigned long long>(r.engine.new_orders), static_cast<unsigned long long>(r.engine.cancels),
                    static_cast<unsigned long long>(r.engine.fills),
                    static_cast<unsigned long long>(r.engine.risk[1] + r.engine.risk[2] + r.engine.risk[3] + r.engine.risk[4] +
                                                    r.engine.risk[5] + r.engine.risk[6] + r.engine.risk[7]),
                    static_cast<unsigned long long>(r.engine.book_errors), static_cast<unsigned long long>(r.feed.gaps),
                    r.killed);
    }
}

void binance_strategies() {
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
    // A consistent book: the mid wanders, levels that would cross it are removed, and the
    // three levels on each side of it are refreshed every update.
    std::map<Price, Qty> bids, asks;
    for (int k = 1; k <= 50; ++k) bids[mid - k] = asks[mid + k] = 1000;
    for (int k = 0; k < 60'000; ++k) {
        mid += static_cast<Price>(rng() % 3) - 1;
        if (k % 7 == 3) {
            const Price px = mid + (rng() % 2 ? 1 : -1);
            msgs.push_back(R"({"stream":"btcusdt@trade","data":{"e":"trade","E":)" + std::to_string(1'700'000'000'000ll + k * 10) +
                           R"(,"s":"BTCUSDT","t":)" + std::to_string(k) + R"(,"p":")" + e8(px * 1'000'000) + R"(","q":")" +
                           e8(static_cast<std::int64_t>(rng() % 2000 + 1) * 1000) + R"(","T":)" +
                           std::to_string(1'700'000'000'000ll + k * 10) + ",\"m\":" + (rng() % 2 ? "true" : "false") +
                           (k % 2 ? ",\"M\":true" : "") + "}}");  // with and without "M": exact and general parsers
        }
        std::string bb, aa;
        auto put = [&](std::string& out, Price p, Qty q) { out += std::string(out.empty() ? "" : ",") + lvl(p, q); };
        while (!bids.empty() && bids.rbegin()->first >= mid) put(bb, bids.rbegin()->first, 0), bids.erase(std::prev(bids.end()));
        while (!asks.empty() && asks.begin()->first <= mid) put(aa, asks.begin()->first, 0), asks.erase(asks.begin());
        for (int j = 1; j <= 3; ++j) {
            const Qty bq = static_cast<Qty>(rng() % 3000), aq = static_cast<Qty>(rng() % 3000);
            put(bb, mid - j, bq);
            put(aa, mid + j, aq);
            if (bq) bids[mid - j] = bq; else bids.erase(mid - j);
            if (aq) asks[mid + j] = aq; else asks.erase(mid + j);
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
    for (StrategyKind kind : kAllStrategies) {
        StrategyParams sp;
        sp.kind = kind;
        with_strategy(kind, [&]<class S>() {
            using E = BasicEngine<S>;
            bn::Sizing z;
            z.max_loss = 1e6;  // keep trading through the whole tape
            const EngineConfig cfg = bn::build_config({s}, z, sp);
            auto engine = std::make_unique<E>(cfg);
            PaperExchange paper(PaperConfig{5'000'000, true});
            Pipeline<E> pipe(*engine, paper, {nullptr, nullptr, false});
            bn::Driver<E> d({s}, pipe);
            d.connected(0);
            d.message(msgs[0], 0);
            d.snapshot(0, snap, 0);
            for (std::size_t k = 1; k < msgs.size(); ++k) d.message(msgs[k], static_cast<Nanos>(k) * 10'000'000);
            std::printf("binance %-5s: hash %016llx pnl %lld fills %llu orders %llu cancels %llu book-errors %llu\n",
                        std::string(S::kName).c_str(), static_cast<unsigned long long>(pipe.hash().value),
                        static_cast<long long>(engine->pnl()), static_cast<unsigned long long>(engine->stats().fills),
                        static_cast<unsigned long long>(engine->stats().new_orders),
                        static_cast<unsigned long long>(engine->stats().cancels),
                        static_cast<unsigned long long>(engine->stats().book_errors));
        });
    }
}

void itch_books() {
    itch::SyntheticConfig cfg;
    cfg.messages = 2'000'000;
    cfg.symbols = 300;
    const auto day = itch::SyntheticDay(cfg).generate();
    auto books = std::make_unique<itch::MarketBooks<>>(1u << 20);
    itch::FrameCursor cur(day.data(), day.size());
    const std::byte* m;
    std::size_t len;
    while (cur.next(m, len)) itch::dispatch(m, len, *books);
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (std::uint16_t loc = 1; loc <= cfg.symbols; ++loc) {
        const itch::Book& b = books->book(loc);
        mix(b.volume);
        mix(b.trades);
        for (std::size_t k = 0; k < b.bids.depth(); ++k) mix(b.bids.level(k).price), mix(b.bids.level(k).shares), mix(b.bids.level(k).orders);
        for (std::size_t k = 0; k < b.asks.depth(); ++k) mix(b.asks.level(k).price), mix(b.asks.level(k).shares), mix(b.asks.level(k).orders);
    }
    const auto& st = books->stats();
    std::printf("itch: books hash %016llx live orders %zu top changes %llu crossed %llu unknown %llu\n",
                static_cast<unsigned long long>(h), books->orders().size(), static_cast<unsigned long long>(st.top_changes),
                static_cast<unsigned long long>(st.crossed_updates), static_cast<unsigned long long>(st.unknown_ref));
}

}  // namespace

int main() {
    sessions();
    binance_strategies();
    itch_books();
    return 0;
}

// The Binance JSON parsers (the one text format on the live market data path), and a
// differential check: the fast parsers must agree with the original ones
// (tests/reference/parsers_v1.hpp) on every input, accepted or not.
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include "cpeed/binance/messages.hpp"
#include "reference/parsers_v1.hpp"

using namespace cpeed;
namespace ref = cpeed::reference;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view s(reinterpret_cast<const char*>(data), size);
    const binance::Scale sc{1'000'000, 1000};
    std::string_view stream, body;
    binance::parse_envelope(s, stream, body);

    binance::DepthUpdate u, u1;
    const bool d = binance::parse_depth_update(s, sc, u), d1 = ref::parse_depth_update_v1(s, sc, u1);
    if (d != d1) std::abort();
    if (d && (u.first_id != u1.first_id || u.last_id != u1.last_id || u.event_ns != u1.event_ns ||
              u.bids.size() != u1.bids.size() || u.asks.size() != u1.asks.size()))
        std::abort();
    for (std::size_t k = 0; d && k < u.bids.size(); ++k)
        if (u.bids[k].price != u1.bids[k].price || u.bids[k].qty != u1.bids[k].qty) std::abort();
    for (std::size_t k = 0; d && k < u.asks.size(); ++k)
        if (u.asks[k].price != u1.asks[k].price || u.asks[k].qty != u1.asks[k].qty) std::abort();

    binance::Trade t{}, t1{};
    const bool tr = binance::parse_trade(s, sc, t), tr1 = ref::parse_trade_v1(s, sc, t1);
    if (tr != tr1) std::abort();
    if (tr && (t.id != t1.id || t.price != t1.price || t.qty != t1.qty || t.buyer_is_maker != t1.buyer_is_maker ||
               t.event_ns != t1.event_ns || t.trade_ns != t1.trade_ns))
        std::abort();

    std::int64_t v = 0, v1 = 0;
    const bool e = parse_e8(s, v), e1 = ref::parse_e8_v1(s, v1);
    if (e != e1 || (e && v != v1)) std::abort();

    binance::Snapshot snap;
    binance::parse_snapshot(s, sc, snap);
    binance::SymbolInfo info;
    binance::parse_exchange_info(s, "BTCUSDT", info);
    std::int64_t px;
    binance::parse_ticker_price(s, px);
    return 0;
}

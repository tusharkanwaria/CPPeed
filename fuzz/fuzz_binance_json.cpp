// The Binance JSON parsers (the one text format on the live market data path).
#include <cstdint>
#include <string_view>
#include "cpeed/binance/messages.hpp"

using namespace cpeed;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view s(reinterpret_cast<const char*>(data), size);
    const binance::Scale sc{1'000'000, 1000};
    std::string_view stream, body;
    binance::parse_envelope(s, stream, body);
    binance::DepthUpdate u;
    binance::parse_depth_update(s, sc, u);
    binance::Trade t;
    binance::parse_trade(s, sc, t);
    binance::Snapshot snap;
    binance::parse_snapshot(s, sc, snap);
    binance::SymbolInfo info;
    binance::parse_exchange_info(s, "BTCUSDT", info);
    std::int64_t px;
    binance::parse_ticker_price(s, px);
    std::int64_t v;
    parse_e8(s, v);
    return 0;
}

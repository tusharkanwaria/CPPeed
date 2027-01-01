// The matching engine on arbitrary command streams, against the reference
// (tests/reference/exchange_diff.hpp): every 8 bytes are one command (new order, cancel or
// replace) on two small books, with prices on and off the grid, sizes including zero, ids
// that are live, stale (filled, cancelled, replaced), or made up, and a pool of 1024 orders
// that fills up. Aborts on any difference in fills, rests, cancels, replaces, rejects or
// book depth; at the end, the engine's ITCH output must rebuild its books, and after
// cancelling every order, the books must be empty on both sides.
#include <cstdint>
#include <cstdlib>
#include <vector>
#include "reference/exchange_diff.hpp"

using namespace cpeed;
using namespace cpeed::exchange;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const std::vector<InstrumentSpec> specs = {{100, 100, 64}, {1, 1, 300}};
    reference::ExchangeDiff x(specs, 1024);
    constexpr std::size_t kRecord = 8;
    for (std::size_t off = 0; off + kRecord <= size; off += kRecord) {
        const std::uint8_t* r = data + off;
        reference::Command c;
        const Instrument ins = static_cast<Instrument>(r[1] % 3);  // 2 is unknown
        const auto& g = specs[ins < specs.size() ? ins : 0];
        // a price around the middle of the grid, in ticks, sometimes off the tick or grid
        const std::int64_t ticks = static_cast<std::int8_t>(r[2]);
        std::int64_t px = std::int64_t(g.min_price) + (std::int64_t(g.levels) / 2 + ticks) * std::int64_t(g.tick);
        if (r[3] & 0x80) px += r[3] & 0x7f;
        const Price price = static_cast<Price>(px < 0 ? 0 : px);
        const Qty qty = static_cast<Qty>(r[4] | (r[5] & 3) << 8);  // 0..1023
        // an id: one of the last 256 that rested, or from the raw bytes
        OrderId id = 0;
        if (!x.ids.empty() && !(r[7] & 0x80)) id = x.ids[x.ids.size() - 1 - (r[6] % std::min<std::size_t>(x.ids.size(), 256))];
        else id = static_cast<OrderId>(r[6]) | static_cast<OrderId>(r[7] & 0x7f) << 8;
        switch (r[0] % 4) {
            case 0:
            case 1: {
                NewOrder& o = c.order;
                o.instrument = ins;
                o.side = r[0] & 4 ? Side::Sell : Side::Buy;
                o.kind = r[0] & 8 ? Kind::Market : Kind::Limit;
                o.tif = r[0] & 16 ? Tif::Ioc : Tif::Day;
                o.price = price;
                o.qty = qty;
                o.owner = r[6];
                o.user_ref = r[7];
                break;
            }
            case 2:
                c.type = reference::Command::Type::Cancel;
                c.id = id;
                c.qty = r[0] & 4 ? qty : 0;
                break;
            default:
                c.type = reference::Command::Type::Replace;
                c.id = id;
                c.price = price;
                c.qty = qty;
                break;
        }
        if (x.apply(c) != 0) std::abort();
        if (!x.same_books(true)) std::abort();
    }
    // The ITCH books live across inputs (65,536 books are too many to build per input):
    // each input ends by cancelling every resting order, so they are empty again.
    static auto* books = new itch::MarketBooks<>(64, sys::PageMode::Small);
    std::size_t consumed = 0;
    if (!x.itch_matches(*books, consumed)) std::abort();
    for (std::size_t k = x.ids.size(); k-- > 0;) {
        reference::Command c;
        c.type = reference::Command::Type::Cancel;
        c.id = x.ids[k];
        if (x.apply(c) != 0) std::abort();
    }
    if (x.e.resting() != 0 || !x.same_books(false) || !x.itch_matches(*books, consumed)) std::abort();
    return 0;
}

// ITCH 5.0 parser and full-market books on arbitrary input. Beyond memory safety (run
// under ASan/UBSan), checks the book's own invariant: every price level must equal the
// sum of the live orders at that price, whatever messages arrive.
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <tuple>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"

using namespace cpeed;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    auto books = std::make_unique<itch::MarketBooks<>>(64, sys::PageMode::Small);  // grows as needed
    const auto* p = reinterpret_cast<const std::byte*>(data);
    itch::FrameCursor cur(p, size);
    const std::byte* m;
    std::size_t len;
    std::map<std::uint16_t, bool> touched;
    while (cur.next(m, len)) {
        itch::dispatch(m, len, *books);
        if (len >= 3) touched[sys::load_be16(m + 1)] = true;
    }
    // Also as one unframed message.
    itch::dispatch(p, size, *books);
    if (books->stats().missing_level != 0) std::abort();
    std::map<std::tuple<std::uint16_t, bool, std::uint32_t>, std::pair<std::uint64_t, std::uint32_t>> agg;
    books->orders().for_each([&](const itch::OrderTable::Slot& s) {
        auto& a = agg[{itch::OrderTable::locate(s), itch::OrderTable::sell(s), s.price}];
        a.first += s.shares;
        ++a.second;
    });
    std::size_t levels = 0;
    for (std::size_t loc = 0; loc < itch::MarketBooks<>::kLocates; ++loc) {
        const itch::Book& b = books->book(static_cast<std::uint16_t>(loc));
        for (std::size_t k = 0; k < b.bids.depth(); ++k, ++levels) {
            const auto& l = b.bids.level(k);
            auto it = agg.find({static_cast<std::uint16_t>(loc), false, l.price});
            if (it == agg.end() || it->second.first != l.shares || it->second.second != l.orders) std::abort();
        }
        for (std::size_t k = 0; k < b.asks.depth(); ++k, ++levels) {
            const auto& l = b.asks.level(k);
            auto it = agg.find({static_cast<std::uint16_t>(loc), true, l.price});
            if (it == agg.end() || it->second.first != l.shares || it->second.second != l.orders) std::abort();
        }
    }
    if (levels != agg.size()) std::abort();
    return 0;
}

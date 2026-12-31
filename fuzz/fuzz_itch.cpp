// ITCH 5.0 parser and full-market books on arbitrary input. Beyond memory safety (run
// under ASan/UBSan), checks the book's own invariant: every price level must equal the
// sum of the live orders at that price, whatever messages arrive; and that the books
// built on the direct-mapped order table equal those built on the hash table alone
// (differential: same levels, statistics and live orders after every input).
//
// The books are built once and emptied after each input (by deleting every live order),
// because constructing books for 65,536 locates per input would dominate the run time.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <vector>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"

using namespace cpeed;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // A 64-slot window: inputs with more than a few orders exercise the side table.
    static auto* books = new itch::MarketBooks<>(64, sys::PageMode::Small);
    static auto* hashed = new itch::MarketBooks<itch::NoListener, itch::HashOrderTable>(64, sys::PageMode::Small);
    const std::uint64_t mismatches_before = books->stats().missing_level;
    const auto* p = reinterpret_cast<const std::byte*>(data);
    itch::FrameCursor cur(p, size);
    const std::byte* m;
    std::size_t len;
    std::set<std::uint16_t> touched;
    while (cur.next(m, len)) {
        itch::dispatch(m, len, *books);
        itch::dispatch(m, len, *hashed);
        if (len >= 3) touched.insert(sys::load_be16(m + 1));
    }
    itch::dispatch(p, size, *books);  // also as one unframed message
    itch::dispatch(p, size, *hashed);
    if (size >= 3) touched.insert(sys::load_be16(p + 1));
    if (books->stats().missing_level != mismatches_before) std::abort();

    std::map<std::tuple<std::uint16_t, bool, std::uint32_t>, std::pair<std::uint64_t, std::uint32_t>> agg;
    std::vector<std::uint64_t> live;
    books->orders().for_each([&](const itch::OrderSlot& s) {
        auto& a = agg[{itch::OrderTable::locate(s), itch::OrderTable::sell(s), s.price}];
        a.first += s.shares;
        ++a.second;
        live.push_back(itch::OrderTable::ref(s));
        if (!touched.count(itch::OrderTable::locate(s))) std::abort();  // an order in a book no message named
    });
    std::size_t levels = 0;
    for (std::uint16_t loc : touched) {
        const itch::Book& b = books->book(loc);
        for (std::size_t k = 0; k < b.bids.depth(); ++k, ++levels) {
            const auto& l = b.bids.level(k);
            auto it = agg.find({loc, false, l.price});
            if (it == agg.end() || it->second.first != l.shares || it->second.second != l.orders) std::abort();
        }
        for (std::size_t k = 0; k < b.asks.depth(); ++k, ++levels) {
            const auto& l = b.asks.level(k);
            auto it = agg.find({loc, true, l.price});
            if (it == agg.end() || it->second.first != l.shares || it->second.second != l.orders) std::abort();
        }
    }
    if (levels != agg.size()) std::abort();

    // Differential: the hash-table books hold exactly the same state.
    std::vector<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> x, y;
    books->orders().for_each([&](const itch::OrderSlot& s) { x.emplace_back(s.key, s.price, s.shares); });
    hashed->orders().for_each([&](const itch::OrderSlot& s) { y.emplace_back(s.key, s.price, s.shares); });
    std::sort(x.begin(), x.end());
    std::sort(y.begin(), y.end());
    if (x != y) std::abort();
    const auto &sa = books->stats(), &sb = hashed->stats();
    if (sa.unknown_ref != sb.unknown_ref || sa.duplicate_ref != sb.duplicate_ref || sa.over_execution != sb.over_execution ||
        sa.missing_level != sb.missing_level || sa.top_changes != sb.top_changes || sa.crossed_updates != sb.crossed_updates)
        std::abort();
    for (std::uint16_t loc : touched) {
        const itch::Book &a = books->book(loc), &b = hashed->book(loc);
        if (a.bids.depth() != b.bids.depth() || a.asks.depth() != b.asks.depth() || a.volume != b.volume ||
            a.notional != b.notional || a.trades != b.trades || a.last_price != b.last_price)
            std::abort();
        for (std::size_t k = 0; k < a.bids.depth(); ++k)
            if (a.bids.level(k).price != b.bids.level(k).price || a.bids.level(k).shares != b.bids.level(k).shares ||
                a.bids.level(k).orders != b.bids.level(k).orders)
                std::abort();
        for (std::size_t k = 0; k < a.asks.depth(); ++k)
            if (a.asks.level(k).price != b.asks.level(k).price || a.asks.level(k).shares != b.asks.level(k).shares ||
                a.asks.level(k).orders != b.asks.level(k).orders)
                std::abort();
    }

    // Empty the books for the next input; deleting every order must leave no levels.
    for (std::uint64_t ref : live) {
        itch::OrderDelete d{};
        d.ref = ref;
        books->on(d);
        hashed->on(d);
    }
    if (books->orders().size() != 0 || books->stats().missing_level != mismatches_before) std::abort();
    if (hashed->orders().size() != 0) std::abort();
    for (std::uint16_t loc : touched)
        if (books->book(loc).bids.depth() || books->book(loc).asks.depth()) std::abort();
    return 0;
}

// ITCH 5.0 parser and full-market books on arbitrary input. Beyond memory safety (run
// under ASan/UBSan), checks the book's own invariant: every price level must equal the
// sum of the live orders at that price, whatever messages arrive.
//
// The books are built once and emptied after each input (by deleting every live order),
// because constructing books for 65,536 locates per input would dominate the run time.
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
    static auto* books = new itch::MarketBooks<>(64, sys::PageMode::Small);  // grows as needed
    const std::uint64_t mismatches_before = books->stats().missing_level;
    const auto* p = reinterpret_cast<const std::byte*>(data);
    itch::FrameCursor cur(p, size);
    const std::byte* m;
    std::size_t len;
    std::set<std::uint16_t> touched;
    while (cur.next(m, len)) {
        itch::dispatch(m, len, *books);
        if (len >= 3) touched.insert(sys::load_be16(m + 1));
    }
    itch::dispatch(p, size, *books);  // also as one unframed message
    if (size >= 3) touched.insert(sys::load_be16(p + 1));
    if (books->stats().missing_level != mismatches_before) std::abort();

    std::map<std::tuple<std::uint16_t, bool, std::uint32_t>, std::pair<std::uint64_t, std::uint32_t>> agg;
    std::vector<std::uint64_t> live;
    books->orders().for_each([&](const itch::OrderTable::Slot& s) {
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

    // Empty the books for the next input; deleting every order must leave no levels.
    for (std::uint64_t ref : live) {
        itch::OrderDelete d{};
        d.ref = ref;
        books->on(d);
    }
    if (books->orders().size() != 0 || books->stats().missing_level != mismatches_before) std::abort();
    for (std::uint16_t loc : touched)
        if (books->book(loc).bids.depth() || books->book(loc).asks.depth()) std::abort();
    return 0;
}

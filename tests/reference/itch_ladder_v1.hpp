#pragma once
// The ITCH price ladder as it was before the SIMD search (include/cpeed/itch/book.hpp),
// kept verbatim except for its name: tests/test_equivalence.cpp checks the new one
// against it.
#include <cstddef>
#include <cstdint>
#include <vector>
#include "cpeed/itch/book.hpp"

namespace cpeed::reference {
namespace itch_v1 {

using itch::Level;
using itch::LadderChange;

template <bool Bid>
class LadderV1 {
public:
    // Ordering key: larger is better (bids: higher price; asks: lower price).
    static constexpr std::uint32_t key(std::uint32_t price) {
        if constexpr (Bid) return price;
        else return ~price;
    }

    bool empty() const { return levels_.empty(); }
    std::size_t depth() const { return levels_.size(); }
    [[gnu::always_inline]] void prefetch_top() const {
        if (!levels_.empty()) __builtin_prefetch(&levels_.back(), 1, 3);
    }
    const Level& best() const { return levels_.back(); }
    const Level& level(std::size_t k) const { return levels_[levels_.size() - 1 - k]; }  // k = 0: best
    void reserve(std::size_t n) { levels_.reserve(n); }
    std::size_t capacity() const { return levels_.capacity(); }

    // Returns true if the top of the book changed.
    bool add(std::uint32_t price, std::uint32_t shares) {
        const std::size_t i = lower(key(price));
        if (i < levels_.size() && levels_[i].price == price) {
            levels_[i].shares += shares;
            ++levels_[i].orders;
            return i + 1 == levels_.size();
        }
        levels_.insert(levels_.begin() + static_cast<std::ptrdiff_t>(i), Level{price, 1, shares});
        return i + 1 == levels_.size();
    }

    // Removes `shares` at `price`; `order_gone` when the order itself left the book.
    LadderChange remove(std::uint32_t price, std::uint32_t shares, bool order_gone) {
        const std::size_t i = lower(key(price));
        if (i == levels_.size() || levels_[i].price != price) [[unlikely]]
            return LadderChange::Missing;
        Level& l = levels_[i];
        const bool top = i + 1 == levels_.size();
        l.shares -= shares;
        l.orders -= order_gone ? 1 : 0;
        if (l.orders == 0) levels_.erase(levels_.begin() + static_cast<std::ptrdiff_t>(i));
        return top ? LadderChange::Top : LadderChange::Inside;
    }

private:
    static constexpr int kLinear = 8;

    // Index of the first level whose key is >= k.
    std::size_t lower(std::uint32_t k) const {
        std::size_t hi = levels_.size();
        for (int s = 0; s < kLinear && hi > 0; ++s, --hi)
            if (key(levels_[hi - 1].price) < k) return hi;
        std::size_t lo = 0;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            if (key(levels_[mid].price) < k) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    std::vector<Level> levels_;
};

}  // namespace itch_v1
using itch_v1::LadderV1;

}  // namespace cpeed::reference

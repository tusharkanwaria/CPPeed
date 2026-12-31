#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include "types.hpp"

namespace cpeed {

// Order-by-order (L3) input, aggregated price ladder. No allocation after construction.
// Prices must lie in [base, base + kLevels). Order id 0 is reserved.
// clear() is O(touched levels): the order table is invalidated by bumping a generation
// counter instead of wiping it, which matters when a feed re-centres the window often.
//
// Latency notes (docs/LATENCY.md):
//  * A bitmap of non-empty levels per side (4096 bits = 64 words) makes finding the next
//    best price after the best level empties a word scan with lzcnt/tzcnt, not a walk
//    over empty levels: O(1) in practice, ~64 word reads in the worst case.
//  * Order slots are 16 bytes (four per cache line): id, then quantity (44 bits), level
//    (12), side (1) and generation (7) packed in one word. The 1 MB table stays in L2.
class OrderBook {
public:
    static constexpr std::size_t kLevels = 4096;
    static constexpr std::size_t kSlots = 1u << 16;  // order hash table
    static constexpr std::size_t kMaxOrders = kSlots / 2;
    static constexpr Qty kMaxOrderQty = (Qty{1} << 44) - 1;

    // Window bases outside [-kMaxBase, kMaxBase] are ignored (the window stays where it
    // was), so that base + level and the engine's arithmetic on prices cannot overflow,
    // whatever a feed sends. (Negative bases are normal: a window centred on a price of
    // a few hundred ticks starts below zero.)
    static constexpr Price kMaxBase = Price{1} << 40;

    explicit OrderBook(Price base = 8000) : base_(valid_base(base) ? base : 0) {}

    // Clear and move the price window to [base, base + kLevels).
    void reset(Price base) {
        clear();
        if (valid_base(base)) [[likely]]
            base_ = base;
    }
    static constexpr bool valid_base(Price base) { return base >= -kMaxBase && base <= kMaxBase; }

    Price window_base() const { return base_; }

    void clear() {
        if (++gen_ > kMaxGen) {  // generation wrapped (every 127 clears): wipe for real
            slots_.fill({});
            gen_ = 1;
        }
        for (int s = 0; s < 2; ++s) {
            if (lo_[s] <= hi_[s]) {
                std::fill(qty_[s].begin() + lo_[s], qty_[s].begin() + hi_[s] + 1, Qty{0});
                std::fill(bits_[s].begin() + (lo_[s] >> 6), bits_[s].begin() + (hi_[s] >> 6) + 1, std::uint64_t{0});
            }
            lo_[s] = static_cast<std::int64_t>(kLevels);
            hi_[s] = -1;
        }
        best_[0] = -1;
        best_[1] = static_cast<std::int64_t>(kLevels);
        orders_ = 0;
        ++top_version_;
    }

    bool add(OrderId id, Side side, Price price, Qty qty) {
        Price level;
        if (id == 0 || qty <= 0 || qty > kMaxOrderQty || !level_of_price(price, level) || orders_ >= kMaxOrders) [[unlikely]]
            return false;
        std::size_t i = home(id);
        while (used(i)) {
            if (slots_[i].id == id) return false;
            i = next(i);
        }
        const int s = index(side);
        slots_[i] = {id, pack(qty, level, s)};
        ++orders_;
        qty_[s][static_cast<std::size_t>(level)] += qty;
        bits_[s][static_cast<std::size_t>(level) >> 6] |= std::uint64_t{1} << (level & 63);
        lo_[s] = std::min(lo_[s], level);
        hi_[s] = std::max(hi_[s], level);
        auto& best = best_[s];
        best = side == Side::Buy ? std::max(best, level) : std::min(best, level);
        top_version_ += best == level;  // the best level changed (new best, or more at it)
        return true;
    }

    // Execution or (partial) cancel of a resting order.
    bool reduce(OrderId id, Qty by) {
        std::size_t i = home(id);
        while (!(used(i) && slots_[i].id == id)) {
            if (!used(i)) return false;
            i = next(i);
        }
        Slot& sl = slots_[i];
        const Qty open = qty_of(sl.meta);
        by = std::min(by, open);
        const std::int64_t level = level_of(sl.meta);
        const int s = side_of(sl.meta);
        if (by == open) erase(i);
        else sl.meta -= static_cast<std::uint64_t>(by);  // quantity is the low field
        Qty& lq = qty_[s][static_cast<std::size_t>(level)];
        lq -= by;
        top_version_ += best_[s] == level;
        if (lq == 0) {
            bits_[s][static_cast<std::size_t>(level) >> 6] &= ~(std::uint64_t{1} << (level & 63));
            if (best_[s] == level) best_[s] = s == 0 ? highest_at_or_below(0, level) : lowest_at_or_above(1, level);
        }
        return true;
    }

    bool has_bid() const { return best_[0] >= 0; }
    bool has_ask() const { return best_[1] < static_cast<std::int64_t>(kLevels); }
    Price best_bid() const { return base_ + best_[0]; }
    Price best_ask() const { return base_ + best_[1]; }
    Qty bid_qty() const { return has_bid() ? qty_[0][best_[0]] : 0; }
    Qty ask_qty() const { return has_ask() ? qty_[1][best_[1]] : 0; }
    std::size_t order_count() const { return orders_; }
    // Changes whenever the best price or the quantity at it changes on either side, so a
    // consumer can tell in one compare that the top of the book is as it last saw it.
    std::uint64_t top_version() const { return top_version_; }

    // Open quantity of a resting order, 0 if it is not (or no longer) in the book.
    Qty resting_qty(OrderId id) const {
        if (id == 0) return 0;
        for (std::size_t i = home(id); used(i); i = next(i))
            if (slots_[i].id == id) return qty_of(slots_[i].meta);
        return 0;
    }

    Qty level_qty(Side side, Price price) const {
        Price level;
        if (!level_of_price(price, level)) return 0;
        return qty_[index(side)][static_cast<std::size_t>(level)];
    }

    // Best price on `side` and its quantity after removing `own` quantity resting at
    // `own_price` (our own order). Returns false if nothing else is on that side.
    bool best_excluding(Side side, Price own_price, Qty own, Price& price, Qty& qty) const {
        const int s = index(side);
        std::int64_t l = best_[s];
        // Only non-empty levels are visited (bitmap), so this is the best level, or the
        // one after it when our own order is all there is at the best.
        while (l >= 0 && l < static_cast<std::int64_t>(kLevels)) {
            Qty q = qty_[s][static_cast<std::size_t>(l)];
            if (base_ + l == own_price) q -= own;
            if (q > 0) {
                price = base_ + l;
                qty = q;
                return true;
            }
            l = s == 0 ? highest_at_or_below(0, l - 1) : lowest_at_or_above(1, l + 1);
        }
        return false;
    }

private:
    struct Slot {
        OrderId id{};
        std::uint64_t meta{};  // qty (bits 0-43) | level (44-55) | side (56) | generation (57-63)
    };
    static_assert(sizeof(Slot) == 16);
    static constexpr std::uint32_t kMaxGen = 127;

    std::uint64_t pack(Qty qty, std::int64_t level, int side) const {
        return static_cast<std::uint64_t>(qty) | (static_cast<std::uint64_t>(level) << 44) |
               (static_cast<std::uint64_t>(side) << 56) | (static_cast<std::uint64_t>(gen_) << 57);
    }
    static Qty qty_of(std::uint64_t m) { return static_cast<Qty>(m & ((std::uint64_t{1} << 44) - 1)); }
    // price - base_, if it is a level of the window. Checked subtraction: a price from a
    // corrupted packet near INT64_MIN or INT64_MAX must be rejected, not wrapped into range.
    bool level_of_price(Price price, Price& level) const {
        return !__builtin_sub_overflow(price, base_, &level) && level >= 0 && level < static_cast<Price>(kLevels);
    }
    static std::int64_t level_of(std::uint64_t m) { return static_cast<std::int64_t>((m >> 44) & 0xFFF); }
    static int side_of(std::uint64_t m) { return static_cast<int>((m >> 56) & 1); }
    static std::uint32_t gen_of(std::uint64_t m) { return static_cast<std::uint32_t>(m >> 57); }

    bool used(std::size_t i) const { return slots_[i].id != 0 && gen_of(slots_[i].meta) == gen_; }

    static std::size_t home(OrderId id) { return (id * 0x9E3779B97F4A7C15ull) >> 48; }
    static std::size_t next(std::size_t i) { return (i + 1) & (kSlots - 1); }

    // Linear-probing deletion by backward shift: no tombstones to degrade lookups.
    void erase(std::size_t hole) {
        for (std::size_t j = next(hole); used(j); j = next(j)) {
            const std::size_t h = home(slots_[j].id);
            if (((j - h) & (kSlots - 1)) >= ((j - hole) & (kSlots - 1))) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole] = {};
        --orders_;
    }

    // Highest non-empty level <= from on side s, or -1.
    std::int64_t highest_at_or_below(int s, std::int64_t from) const {
        if (from < 0) return -1;
        auto w = static_cast<std::size_t>(from >> 6);
        std::uint64_t word = bits_[s][w] & (~std::uint64_t{0} >> (63 - (from & 63)));
        for (;;) {
            if (word) return static_cast<std::int64_t>((w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(word)));
            if (w == 0) return -1;
            word = bits_[s][--w];
        }
    }

    // Lowest non-empty level >= from on side s, or kLevels.
    std::int64_t lowest_at_or_above(int s, std::int64_t from) const {
        if (from >= static_cast<std::int64_t>(kLevels)) return static_cast<std::int64_t>(kLevels);
        auto w = static_cast<std::size_t>(from >> 6);
        std::uint64_t word = bits_[s][w] & (~std::uint64_t{0} << (from & 63));
        for (;;) {
            if (word) return static_cast<std::int64_t>((w << 6) + static_cast<std::size_t>(std::countr_zero(word)));
            if (++w == kWords) return static_cast<std::int64_t>(kLevels);
            word = bits_[s][w];
        }
    }

    static constexpr std::size_t kWords = kLevels / 64;

    Price base_;
    std::array<Slot, kSlots> slots_{};
    std::array<std::array<Qty, kLevels>, 2> qty_{};
    std::array<std::array<std::uint64_t, kWords>, 2> bits_{};
    std::int64_t best_[2]{-1, static_cast<std::int64_t>(kLevels)};
    std::size_t orders_{0};
    std::uint64_t top_version_{0};
    std::uint32_t gen_{1};
    std::int64_t lo_[2]{static_cast<std::int64_t>(kLevels), static_cast<std::int64_t>(kLevels)};
    std::int64_t hi_[2]{-1, -1};
};

}  // namespace cpeed

#pragma once
// Full-market L3 order books from ITCH 5.0: every order of every symbol, aggregated into
// price levels per side.
//
// Layout choices (see docs/LATENCY.md for measurements):
//  * Orders live in a table indexed directly by order reference number (16-byte slots,
//    four per cache line, allocated up front on huge pages), with a hash table on the
//    side for the few orders that outlive their slot. ITCH E/X/D/U messages carry only
//    the reference number, so this lookup is the main cost of a message; references are
//    increasing and most orders are short-lived, so the slot is usually still in cache.
//    The caller can also prefetch the next messages' slots.
//  * Books are indexed directly by the 16-bit stock locate code in the message header:
//    no symbol hashing on the hot path.
//  * Each side is an array of price levels sorted so the best level is at the back,
//    with the levels' prices also in an array of their own. Almost all activity is at or
//    near the touch, so the level is found by comparing the best eight prices at once
//    (SSE2), then the next eight, and inserting or erasing there moves few bytes. Far
//    levels fall back to binary search.
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>
#include "../sys/memory.hpp"
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include "messages.hpp"

namespace cpeed::itch {

struct Level {
    std::uint32_t price;
    std::uint32_t orders;
    std::uint64_t shares;
};

enum class LadderChange : std::uint8_t { Inside, Top, Missing };

// One allocation per ladder side: the levels' ordering keys (4 bytes each, searched with
// SIMD) followed by the levels themselves (16 bytes each), both ordered worst to best.
class LevelStore {
public:
    LevelStore() = default;
    LevelStore(const LevelStore&) = delete;
    LevelStore& operator=(const LevelStore&) = delete;
    LevelStore(LevelStore&& o) noexcept
        : keys_(std::exchange(o.keys_, nullptr)), levels_(std::exchange(o.levels_, nullptr)),
          size_(std::exchange(o.size_, 0)), cap_(std::exchange(o.cap_, 0)) {}
    LevelStore& operator=(LevelStore&& o) noexcept {
        std::swap(keys_, o.keys_);
        std::swap(levels_, o.levels_);
        std::swap(size_, o.size_);
        std::swap(cap_, o.cap_);
        return *this;
    }
    ~LevelStore() { release(); }

    std::size_t size() const { return size_; }
    std::size_t capacity() const { return cap_; }
    const std::int32_t* keys() const { return keys_; }
    Level* levels() { return levels_; }
    const Level* levels() const { return levels_; }

    void reserve(std::size_t n) {
        if (n > cap_) regrow(n);
    }
    void insert(std::size_t i, std::int32_t key, const Level& l) {
        if (size_ == cap_) [[unlikely]]
            regrow(cap_ ? 2 * std::size_t{cap_} : 16);
        Level* lv = levels();
        const std::size_t n = size_ - i;  // levels behind the new one (better than it)
        if (n <= kInlineMove) [[likely]] {  // usually 0-3: a call to memmove costs more than the move
            for (std::size_t j = size_; j > i; --j) {
                keys_[j] = keys_[j - 1];
                lv[j] = lv[j - 1];
            }
        } else {
            std::memmove(keys_ + i + 1, keys_ + i, n * sizeof(std::int32_t));
            std::memmove(lv + i + 1, lv + i, n * sizeof(Level));
        }
        keys_[i] = key;
        lv[i] = l;
        ++size_;
    }
    void erase(std::size_t i) {
        Level* lv = levels();
        const std::size_t n = size_ - i - 1;
        if (n <= kInlineMove) [[likely]] {
            for (std::size_t j = i; j + 1 < size_; ++j) {
                keys_[j] = keys_[j + 1];
                lv[j] = lv[j + 1];
            }
        } else {
            std::memmove(keys_ + i, keys_ + i + 1, n * sizeof(std::int32_t));
            std::memmove(lv + i, lv + i + 1, n * sizeof(Level));
        }
        --size_;
    }

private:
    static constexpr std::align_val_t kAlign{64};
    static constexpr std::size_t kInlineMove = 8;

    [[gnu::noinline]] void regrow(std::size_t n) {
        n = (n + 15) & ~std::size_t{15};  // keys end on a 64-byte boundary: levels start on one
        auto* k = static_cast<std::int32_t*>(::operator new(n * (sizeof(std::int32_t) + sizeof(Level)), kAlign));
        if (size_) {
            std::memcpy(k, keys_, size_ * sizeof(std::int32_t));
            std::memcpy(reinterpret_cast<Level*>(k + n), levels(), size_ * sizeof(Level));
        }
        release();
        keys_ = k;
        levels_ = reinterpret_cast<Level*>(k + n);
        cap_ = static_cast<std::uint32_t>(n);
    }
    void release() {
        if (keys_) ::operator delete(keys_, kAlign);
        keys_ = nullptr;
        levels_ = nullptr;
    }

    std::int32_t* keys_{nullptr};
    Level* levels_{nullptr};  // in the same allocation, after the keys
    std::uint32_t size_{0}, cap_{0};
};
static_assert(sizeof(LevelStore) == 24);

template <bool Bid>
class Ladder {
public:
    // Ordering key: larger is better (bids: higher price; asks: lower price).
    static constexpr std::uint32_t key(std::uint32_t price) {
        if constexpr (Bid) return price;
        else return ~price;
    }
    // As stored: sign bit flipped, so that SSE2's signed compare orders keys as unsigned.
    static constexpr std::int32_t stored_key(std::uint32_t price) {
        return static_cast<std::int32_t>(key(price) ^ 0x8000'0000u);
    }

    bool empty() const { return store_.size() == 0; }
    std::size_t depth() const { return store_.size(); }
    // The best level, and the keys of the best levels (the first search step).
    [[gnu::always_inline]] void prefetch_top() const {
        const std::size_t n = store_.size();
        if (n == 0) return;
        __builtin_prefetch(&store_.levels()[n - 1], 1, 3);
        __builtin_prefetch(&store_.keys()[n - 1], 0, 3);
    }
    const Level& best() const { return store_.levels()[store_.size() - 1]; }
    const Level& level(std::size_t k) const { return store_.levels()[store_.size() - 1 - k]; }  // k = 0: best
    void reserve(std::size_t n) { store_.reserve(n); }
    std::size_t capacity() const { return store_.capacity(); }

    // Returns true if the top of the book changed.
    bool add(std::uint32_t price, std::uint32_t shares) {
        const std::size_t i = lower(stored_key(price));
        Level* lv = store_.levels();
        if (i < store_.size() && lv[i].price == price) {
            lv[i].shares += shares;
            ++lv[i].orders;
            return i + 1 == store_.size();
        }
        store_.insert(i, stored_key(price), Level{price, 1, shares});
        return i + 1 == store_.size();
    }

    // Removes `shares` at `price`; `order_gone` when the order itself left the book.
    LadderChange remove(std::uint32_t price, std::uint32_t shares, bool order_gone) {
        const std::size_t i = lower(stored_key(price));
        Level* lv = store_.levels();
        if (i == store_.size() || lv[i].price != price) [[unlikely]]
            return LadderChange::Missing;
        Level& l = lv[i];
        const bool top = i + 1 == store_.size();
        l.shares -= shares;
        l.orders -= order_gone ? 1 : 0;
        if (l.orders == 0) store_.erase(i);
        return top ? LadderChange::Top : LadderChange::Inside;
    }

private:
    // Searched eight levels at a time from the best: on 30 Jan 2019, 92% of operations
    // land within 16 levels of the best and 97% within 32. Deeper: binary search.
    static constexpr int kSimdChunks = 4;

    // Index of the first level whose key is >= k (keys are unique and ascending).
    std::size_t lower(std::int32_t k) const {
        const std::int32_t* p = store_.keys();
        std::size_t hi = store_.size();
        // The best level, or a new best: over a third of all operations, two compares.
        if (hi == 0 || p[hi - 1] < k) return hi;
        if (p[hi - 1] == k) return hi - 1;
#if defined(__SSE2__)
        const __m128i kv = _mm_set1_epi32(k);
        for (int c = 0; c < kSimdChunks && hi >= 8; ++c, hi -= 8) {
            const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + hi - 8));
            const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + hi - 4));
            const int below = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmplt_epi32(a, kv))) |
                              _mm_movemask_ps(_mm_castsi128_ps(_mm_cmplt_epi32(b, kv))) << 4;
            // Keys ascend, so the keys below k are the chunk's first ones: `below` is a run
            // of low bits. If the chunk's first key is below k, the answer is in this chunk,
            // right after that run. (Counting trailing zeros of ~below: one bsf, where
            // popcount would be a library call on baseline x86-64.)
            if (below & 1) return hi - 8 + static_cast<std::size_t>(__builtin_ctz(~static_cast<unsigned>(below)));
        }
        if (hi < 8) {  // the front of the ladder
            while (hi > 0 && p[hi - 1] >= k) --hi;
            return hi;
        }
#endif
        std::size_t lo = 0;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            if (p[mid] < k) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    LevelStore store_;
};

struct Book {
    Ladder<true> bids;
    Ladder<false> asks;
    Symbol symbol{};
    std::uint64_t volume{}, notional{}, trades{};  // printable executions (notional in price units x shares)
    std::uint32_t last_price{};
    char trading_state{' '};
    bool listed{false};

    bool crossed() const { return !bids.empty() && !asks.empty() && bids.best().price >= asks.best().price; }
};

// Order reference number -> (locate, side, price, open shares): one 16-byte slot.
struct OrderSlot {
    std::uint64_t key;  // ref+1 (bits 0-46) | sell (bit 47) | locate (bits 48-63); 0 = empty
    std::uint32_t price;
    std::uint32_t shares;
};
static_assert(sizeof(OrderSlot) == 16);

struct OrderKey {
    using Slot = OrderSlot;
    // 16.7 M slots, 256 MB: measured fastest on a full NASDAQ day (docs/LATENCY.md, section 8).
    static constexpr std::size_t kDefaultSlots = std::size_t{1} << 24;
    static constexpr unsigned kRefBits = 47;
    static constexpr std::uint64_t kRefMask = (1ull << kRefBits) - 1;

    static std::uint64_t ref(const Slot& s) { return (s.key & kRefMask) - 1; }
    static std::uint16_t locate(const Slot& s) { return static_cast<std::uint16_t>(s.key >> 48); }
    static bool sell(const Slot& s) { return (s.key >> kRefBits) & 1u; }
    // ref + 1 must fit in 47 bits and not be 0 (the empty-slot marker). Without this
    // check reference 2^64 - 1 wrapped to 0 and "found" an empty slot: a delete for it
    // corrupted the live-order count, an add created an order no lookup could see.
    static bool valid(std::uint64_t ref) { return ref < kRefMask; }
    static std::uint64_t pack(std::uint64_t tag, std::uint16_t locate, bool sell) {
        return tag | (static_cast<std::uint64_t>(sell) << kRefBits) | (static_cast<std::uint64_t>(locate) << 48);
    }
};

// Open-addressing hash table: Fibonacci hash, linear probing, backward-shift deletion
// (no tombstones), allocated up front. Works for any reference numbers. On its own it
// was the order table until the direct-mapped one below replaced it; it is still the
// side table of that one, and `cpeed_itch --table hash` uses it alone for comparison.
class HashOrderTable : public OrderKey {
public:
    static constexpr double kMaxLoad = 0.5;

    explicit HashOrderTable(std::size_t capacity = 1u << 22, sys::PageMode pages = sys::PageMode::Auto) : pages_(pages) {
        std::size_t cap = 16;
        while (cap < capacity) cap <<= 1;
        allocate(cap);
    }

    Slot* find(std::uint64_t ref) {
        if (!valid(ref)) [[unlikely]]
            return nullptr;
        const std::uint64_t tag = ref + 1;
        for (std::size_t i = home(tag);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if ((s.key & kRefMask) == tag) return &s;
            if (s.key == 0) return nullptr;
        }
    }

    [[gnu::always_inline]] void prefetch(std::uint64_t ref) const { __builtin_prefetch(&slots_[home(ref + 1)], 1, 3); }

    // False if the reference is already live or does not fit in 47 bits.
    bool insert(std::uint64_t ref, std::uint16_t locate, bool sell, std::uint32_t price, std::uint32_t shares) {
        if (!valid(ref)) [[unlikely]]
            return false;
        const std::uint64_t tag = ref + 1;
        if (size_ + 1 > limit_) [[unlikely]]
            grow();
        std::size_t i = home(tag);
        for (; slots_[i].key != 0; i = (i + 1) & mask_)
            if ((slots_[i].key & kRefMask) == tag) return false;
        slots_[i] = {pack(tag, locate, sell), price, shares};
        if (++size_ > peak_) peak_ = size_;
        return true;
    }

    // A slot whose reference the caller knows is not in this table.
    void insert_new(const Slot& slot) {
        if (size_ + 1 > limit_) [[unlikely]]
            grow();
        std::size_t i = home(slot.key & kRefMask);
        while (slots_[i].key != 0) i = (i + 1) & mask_;
        slots_[i] = slot;
        if (++size_ > peak_) peak_ = size_;
    }

    // Linear-probing deletion by backward shift: later entries of the cluster move into
    // the hole if that does not take them before their home slot. Invalidates pointers.
    void erase(Slot* s) {
        std::size_t hole = static_cast<std::size_t>(s - slots_);
        for (std::size_t j = (hole + 1) & mask_; slots_[j].key != 0; j = (j + 1) & mask_) {
            const std::size_t h = home(slots_[j].key & kRefMask);
            if (((j - h) & mask_) >= ((j - hole) & mask_)) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole] = Slot{};
        --size_;
    }

    template <class F>
    void for_each(F&& f) const {
        for (std::size_t i = 0; i <= mask_; ++i)
            if (slots_[i].key) f(slots_[i]);
    }

    std::size_t size() const { return size_; }
    std::size_t peak() const { return peak_; }
    std::size_t capacity() const { return mask_ + 1; }
    std::size_t rehashes() const { return rehashes_; }
    const sys::PageBuffer& memory() const { return mem_; }

private:
    std::size_t home(std::uint64_t tag) const { return static_cast<std::size_t>((tag * 0x9E3779B97F4A7C15ull) >> shift_); }

    void allocate(std::size_t cap) {
        mem_ = sys::PageBuffer::allocate(cap * sizeof(Slot), pages_);
        if (!mem_) mem_ = sys::PageBuffer::allocate(cap * sizeof(Slot), sys::PageMode::Small);
        slots_ = static_cast<Slot*>(mem_.data());
        mask_ = cap - 1;
        shift_ = 64u - static_cast<unsigned>(__builtin_ctzll(cap));
        limit_ = static_cast<std::size_t>(static_cast<double>(cap) * kMaxLoad);
    }

    // Off the fast path: only when the table outgrows its initial size (size it up front).
    [[gnu::noinline]] void grow() {
        sys::PageBuffer old = std::move(mem_);
        const Slot* old_slots = static_cast<const Slot*>(old.data());
        const std::size_t old_cap = mask_ + 1;
        allocate(old_cap * 2);
        for (std::size_t i = 0; i < old_cap; ++i) {
            if (!old_slots[i].key) continue;
            std::size_t j = home(old_slots[i].key & kRefMask);
            while (slots_[j].key) j = (j + 1) & mask_;
            slots_[j] = old_slots[i];
        }
        ++rehashes_;
    }

    sys::PageMode pages_;
    sys::PageBuffer mem_;
    Slot* slots_{nullptr};
    std::size_t mask_{0}, limit_{0}, size_{0}, peak_{0}, rehashes_{0};
    unsigned shift_{64};
};

// The order table: direct-mapped by reference number, slot = (ref + 1) mod C.
//
// NASDAQ hands out reference numbers in increasing order as orders arrive, and most
// orders are cancelled, executed or replaced soon after: the order a message touches was
// usually added a few thousand references ago. A hash spreads those recent orders across
// the whole table, so nearly every lookup is a cache miss. Indexing by the reference
// itself keeps them together: adds write consecutive slots, and lookups land in the
// last few hundred kilobytes of slots, which are still in cache. A lookup is one load
// and compare, a delete is one store, and there is no probing.
//
// An order still live when its slot comes round again (C references later) moves to a
// hash table on the side; so does anything arriving out of order. The side table can
// only hold a reference if some reference at least C larger has been inserted (an order
// is moved aside only by a newer one in its slot, which is at least C larger), so a miss
// in the window costs nothing extra until then: unknown references and adds of new ones
// never touch the side table on a normal day. Any sequence of references gives the same
// results as the hash table alone; only the speed depends on them being increasing.
class OrderTable : public OrderKey {
public:
    // `capacity` slots in the window (rounded up to a power of two), a quarter of that in
    // the side table. The side table holds the long-lived orders (on 30 Jan 2019 with
    // 2^24 slots: up to 1.4 M of 1.7 M live orders), so it is sized up front: growing it
    // is a rehash in the middle of the day (milliseconds).
    explicit OrderTable(std::size_t capacity = kDefaultSlots, sys::PageMode pages = sys::PageMode::Auto)
        : side_(std::max<std::size_t>(capacity / 4, 16), pages) {
        std::size_t cap = 16;
        while (cap < capacity) cap <<= 1;
        mem_ = sys::PageBuffer::allocate(cap * sizeof(Slot), pages);
        if (!mem_) mem_ = sys::PageBuffer::allocate(cap * sizeof(Slot), sys::PageMode::Small);
        slots_ = static_cast<Slot*>(mem_.data());
        mask_ = cap - 1;
    }

    Slot* find(std::uint64_t ref) {
        if (!valid(ref)) [[unlikely]]
            return nullptr;
        const std::uint64_t tag = ref + 1;
        Slot& s = slots_[tag & mask_];
        if ((s.key & kRefMask) == tag) [[likely]]
            return &s;
        return may_be_aside(tag) ? side_.find(ref) : nullptr;
    }

    [[gnu::always_inline]] void prefetch(std::uint64_t ref) const { __builtin_prefetch(&slots_[(ref + 1) & mask_], 1, 3); }

    // False if the reference is already live or does not fit in 47 bits.
    bool insert(std::uint64_t ref, std::uint16_t locate, bool sell, std::uint32_t price, std::uint32_t shares) {
        if (!valid(ref)) [[unlikely]]
            return false;
        const std::uint64_t tag = ref + 1;
        Slot& s = slots_[tag & mask_];
        const std::uint64_t held = s.key & kRefMask;
        if (held == tag) return false;
        if (held > tag) [[unlikely]]  // older than the slot's order: it goes aside
            return insert_aside(ref, locate, sell, price, shares);
        if (may_be_aside(tag) && side_.find(ref)) [[unlikely]]
            return false;
        if (held != 0) [[unlikely]] {  // the slot's order is still live a full lap later
            side_.insert_new(s);
            ++moved_aside_;
            --in_window_;
        }
        s = {pack(tag, locate, sell), price, shares};
        if (tag > max_tag_) max_tag_ = tag;
        ++in_window_;
        note_size();
        return true;
    }

    // Invalidates pointers into the side table, not into the window.
    void erase(Slot* s) {
        const auto offset = reinterpret_cast<std::uintptr_t>(s) - reinterpret_cast<std::uintptr_t>(slots_);
        if (offset <= mask_ * sizeof(Slot)) [[likely]] {
            s->key = 0;
            --in_window_;
        } else {
            side_.erase(s);
        }
    }

    template <class F>
    void for_each(F&& f) const {
        for (std::size_t i = 0; i <= mask_; ++i)
            if (slots_[i].key) f(slots_[i]);
        side_.for_each(f);
    }

    std::size_t size() const { return in_window_ + side_.size(); }
    std::size_t peak() const { return peak_; }
    std::size_t capacity() const { return mask_ + 1; }
    std::size_t rehashes() const { return side_.rehashes(); }
    const sys::PageBuffer& memory() const { return mem_; }
    const HashOrderTable& side() const { return side_; }
    std::size_t moved_aside() const { return moved_aside_; }

private:
    bool may_be_aside(std::uint64_t tag) const { return side_.size() != 0 && tag + mask_ < max_tag_; }

    [[gnu::noinline]] bool insert_aside(std::uint64_t ref, std::uint16_t locate, bool sell, std::uint32_t price,
                                        std::uint32_t shares) {
        if (!side_.insert(ref, locate, sell, price, shares)) return false;
        ++moved_aside_;
        note_size();
        return true;
    }

    void note_size() {
        const std::size_t n = in_window_ + side_.size();
        if (n > peak_) peak_ = n;
    }

    HashOrderTable side_;
    sys::PageBuffer mem_;
    Slot* slots_{nullptr};
    std::size_t mask_{0}, in_window_{0}, peak_{0}, moved_aside_{0};
    std::uint64_t max_tag_{0};
};

struct BookStats {
    std::uint64_t unknown_ref{};      // E/X/D/U for an order not in the book
    std::uint64_t duplicate_ref{};    // add of a reference that is already live
    std::uint64_t over_execution{};   // executed/cancelled more than the open quantity
    std::uint64_t missing_level{};    // book/order table disagreement (must stay 0)
    std::uint64_t crossed_updates{};  // top-of-book changes that left the book crossed
    std::array<std::uint32_t, 24> crossed_by_hour{};  // when (ITCH time) they happened
    std::uint64_t top_changes{};
    std::uint32_t symbols{};
};

struct NoListener {
    void on_top(std::uint16_t, const Book&, std::uint64_t) {}
    void on_trade(std::uint16_t, const Book&, std::uint32_t, std::uint64_t, char, std::uint64_t) {}
};

// A print: an execution that counts towards volume (E; C marked printable; P; Q), with
// its match number. A listener that declares on_print(const Print&) gets every one, and
// on_broken(match, timestamp) for broken trades (B); listeners without them pay nothing.
struct Print {
    std::uint64_t match;
    std::uint64_t timestamp;  // ns since midnight
    std::uint64_t shares;
    std::uint32_t price;
    std::uint16_t locate;
    char type;   // E, C, P or Q
    char cross;  // Q: O opening, C closing, H halt/IPO, I intraday; otherwise ' '
};

// The ITCH handler that maintains the books. `Listener` sees top-of-book changes and
// executions (a strategy, a shared-memory publisher); the default compiles away.
// 1: the message carries an order reference at offset 11; 2: also a new one at 19 (U).
inline constexpr std::array<std::uint8_t, 256> kPrefetchKind = [] {
    std::array<std::uint8_t, 256> k{};
    k['A'] = k['F'] = k['D'] = k['X'] = k['E'] = k['C'] = 1;
    k['U'] = 2;
    return k;
}();

template <class Listener = NoListener, class Table = OrderTable>
class MarketBooks {
public:
    static constexpr std::size_t kLocates = 65536;
    static constexpr std::size_t kReserveLevels = 64;

    explicit MarketBooks(std::size_t order_capacity = OrderKey::kDefaultSlots, sys::PageMode pages = sys::PageMode::Auto,
                         Listener listener = {})
        : orders_(order_capacity, pages), books_(kLocates), listener_(std::move(listener)) {}

    void on(const StockDirectory& m) {
        Book& b = books_[m.locate];
        if (!b.listed) ++stats_.symbols;
        b.symbol = m.stock;
        b.listed = true;
        b.bids.reserve(kReserveLevels);  // allocate before trading starts, not on the first add
        b.asks.reserve(kReserveLevels);
    }

    void on(const StockTradingAction& m) { books_[m.locate].trading_state = m.state; }

    void on(const AddOrder& m) {
        if (!orders_.insert(m.ref, m.locate, m.side == 'S', m.price, m.shares)) [[unlikely]] {
            ++stats_.duplicate_ref;
            return;
        }
        Book& b = books_[m.locate];
        const bool top = m.side == 'S' ? b.asks.add(m.price, m.shares) : b.bids.add(m.price, m.shares);
        if (top) top_changed(m.locate, b, m.timestamp);
    }

    void on(const OrderExecuted& m) {
        note_print(m.match, 'E', ' ');
        reduce(m.ref, m.shares, 0, true, true, m.timestamp);
    }
    void on(const OrderExecutedWithPrice& m) {
        note_print(m.match, 'C', ' ');
        reduce(m.ref, m.shares, m.price, true, m.printable == 'Y', m.timestamp);
    }
    void on(const OrderCancel& m) { reduce(m.ref, m.shares, 0, false, false, m.timestamp); }
    void on(const OrderDelete& m) { reduce(m.ref, ~0u, 0, false, false, m.timestamp); }

    void on(const OrderReplace& m) {
        typename Table::Slot* s = orders_.find(m.old_ref);
        if (!s) [[unlikely]] {
            ++stats_.unknown_ref;
            return;
        }
        const std::uint16_t loc = Table::locate(*s);
        const bool sell = Table::sell(*s);
        const std::uint32_t price = s->price, shares = s->shares;
        orders_.erase(s);
        Book& b = books_[loc];
        bool top = remove_level(b, sell, price, shares, true);
        if (orders_.insert(m.new_ref, loc, sell, m.price, m.shares)) [[likely]]
            top |= sell ? b.asks.add(m.price, m.shares) : b.bids.add(m.price, m.shares);
        else
            ++stats_.duplicate_ref;
        if (top) top_changed(loc, b, m.timestamp);
    }

    // Executions against non-displayed orders and crosses: volume only.
    void on(const Trade& m) {
        note_print(m.match, 'P', ' ');
        print(m.locate, m.price, m.shares, m.side, m.timestamp);
    }
    void on(const CrossTrade& m) {
        note_print(m.match, 'Q', m.cross_type);
        if (m.shares) print(m.locate, m.price, m.shares, ' ', m.timestamp);
    }
    // A broken trade: the book is unchanged (the shares are gone either way); only a
    // listener that tracks prints (VWAP, volume) has something to undo.
    void on(const BrokenTrade& m) {
        if constexpr (requires { listener_.on_broken(m.match, m.timestamp); }) listener_.on_broken(m.match, m.timestamp);
    }

    [[gnu::always_inline]] void prefetch(std::uint64_t ref) const { orders_.prefetch(ref); }

    // Everything a message will touch, issued a few messages ahead: its order-table slot
    // (for a replace, the new reference's slot too) and its book. The reference sits at
    // offset 11 in A/F/E/C/X/D/U; the stock locate at offset 1 in every message. Which
    // types carry a reference is a table lookup, not a chain of compares: message types
    // arrive in no predictable order, and a mispredicted branch here costs more than the
    // prefetch saves.
    //
    // always_inline is required, not a hint: a function whose only effect is a prefetch
    // looks pure to GCC, which then deletes calls to it whose result is unused (it did:
    // the prefetches silently vanished, see docs/LATENCY.md). Inlined, the builtin stays.
    [[gnu::always_inline]] void prefetch_message(const std::byte* m, std::size_t len) const {
        const std::uint8_t kind = kPrefetchKind[static_cast<unsigned char>(m[0])];
        if (kind && len >= 19) orders_.prefetch(sys::load_be64(m + 11));
        if (kind == 2 && len >= 27) orders_.prefetch(sys::load_be64(m + 19));
        __builtin_prefetch(&books_[sys::load_be16(m + 1)], 0, 3);
    }

    // Second stage, closer to the message (its book is in cache by now): the best level
    // of each side, where almost every add, cancel and execution lands.
    [[gnu::always_inline]] void prefetch_levels(const std::byte* m, std::size_t len) const {
        if (len < 3) [[unlikely]]
            return;
        const Book& b = books_[sys::load_be16(m + 1)];
        b.bids.prefetch_top();
        b.asks.prefetch_top();
    }

    const Book& book(std::uint16_t locate) const { return books_[locate]; }
    std::uint16_t locate_of(std::string_view sym) const {
        for (std::size_t i = 0; i < kLocates; ++i)
            if (books_[i].listed && trim(books_[i].symbol) == sym) return static_cast<std::uint16_t>(i);
        return 0;
    }
    const BookStats& stats() const { return stats_; }
    const Table& orders() const { return orders_; }
    Listener& listener() { return listener_; }

private:
    bool remove_level(Book& b, bool sell, std::uint32_t price, std::uint32_t shares, bool gone) {
        const LadderChange c = sell ? b.asks.remove(price, shares, gone) : b.bids.remove(price, shares, gone);
        if (c == LadderChange::Missing) [[unlikely]]
            ++stats_.missing_level;
        return c == LadderChange::Top;
    }

    void reduce(std::uint64_t ref, std::uint32_t shares, std::uint32_t exec_price, bool execution, bool printable,
                std::uint64_t ts) {
        typename Table::Slot* s = orders_.find(ref);
        if (!s) [[unlikely]] {
            ++stats_.unknown_ref;
            return;
        }
        if (shares > s->shares) {
            if (shares != ~0u) ++stats_.over_execution;
            shares = s->shares;
        }
        const std::uint16_t loc = Table::locate(*s);
        const bool sell = Table::sell(*s);
        const std::uint32_t price = s->price;
        s->shares -= shares;
        const bool gone = s->shares == 0;
        if (gone) orders_.erase(s);
        Book& b = books_[loc];
        const bool top = remove_level(b, sell, price, shares, gone);
        if (execution) {
            const std::uint32_t px = exec_price ? exec_price : price;
            if (printable) {
                b.volume += shares;
                b.notional += static_cast<std::uint64_t>(px) * shares;
                ++b.trades;
                b.last_price = px;
                if constexpr (kPrints) listener_.on_print(Print{print_.match, ts, shares, px, loc, print_.type, ' '});
            }
            listener_.on_trade(loc, b, px, shares, sell ? 'S' : 'B', ts);
        }
        if (top) top_changed(loc, b, ts);
    }

    void print(std::uint16_t loc, std::uint32_t price, std::uint64_t shares, char side, std::uint64_t ts) {
        Book& b = books_[loc];
        b.volume += shares;
        b.notional += static_cast<std::uint64_t>(price) * shares;
        ++b.trades;
        b.last_price = price;
        if constexpr (kPrints) listener_.on_print(Print{print_.match, ts, shares, price, loc, print_.type, print_.cross});
        listener_.on_trade(loc, b, price, shares, side, ts);
    }

    void top_changed(std::uint16_t loc, const Book& b, std::uint64_t ts) {
        ++stats_.top_changes;
        if (b.crossed()) [[unlikely]] {
            ++stats_.crossed_updates;
            ++stats_.crossed_by_hour[(ts / 3'600'000'000'000ull) % 24];
        }
        listener_.on_top(loc, b, ts);
    }

    // The print hook. The match number and type reach the print through these fields, not
    // through more arguments to reduce(), which is then unchanged for listeners that do not
    // take prints: nothing here is written or read for them. (Inlining on this path is
    // fragile: a program that also instantiated MarketBooks<HourlyVwap> cost the default
    // handler 10 instructions per message, because GCC then stopped inlining the order
    // table insert and the ladder remove into it. So VWAP is its own program, cpeed_vwap.)
    static constexpr bool kPrints = requires(Listener& l, const Print& p) { l.on_print(p); };
    struct PrintNote {
        std::uint64_t match = 0;
        char type = ' ', cross = ' ';
    };
    void note_print(std::uint64_t match, char type, char cross) {
        if constexpr (kPrints) print_ = PrintNote{match, type, cross};
    }

    Table orders_;
    std::vector<Book> books_;
    BookStats stats_{};
    Listener listener_;
    PrintNote print_{};
};

}  // namespace cpeed::itch

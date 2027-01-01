#pragma once
// The exchange side: a price-time priority matching engine for many instruments.
//
// What it does. Limit and market orders, day (the unfilled part rests) or
// immediate-or-cancel, partial fills against as many resting orders and price levels as
// needed, cancels of all or part of an order (a partial cancel keeps time priority), and
// replaces (new price and size, new order id, back of the queue: as NASDAQ's OUCH replace
// and ITCH 'U'). Every event goes to a Sink (template parameter, no virtual calls): the
// private reports a gateway sends to the order's owner, and everything a public ITCH feed
// needs (exchange/itch_out.hpp turns it into ITCH 5.0).
//
// How. Nothing on the order path allocates, hashes or walks a tree:
//  * Orders live in a pool of 32-byte nodes allocated up front. The engine assigns order
//    ids and encodes the node's slot in them (id = generation << slot bits | slot), so
//    finding an order is one array index and one compare (a stale id, of an order already
//    gone, has the wrong generation and is rejected).
//  * Each instrument has a fixed price grid (min_price + i x tick, i < levels). A side is
//    an array of levels indexed by i; each level is an intrusive FIFO of its orders
//    (head, tail, prev/next in the nodes), so time priority is the list order and a cancel
//    unlinks in O(1).
//  * A two-level bitmap of non-empty levels per side finds the next best price after a
//    level empties with two or three lzcnt/tzcnt instructions.
// Prices are in ITCH units (1/10,000 USD); a price off the grid or not on a tick is
// rejected. Self-trade prevention, auctions and hidden orders are not implemented.
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace cpeed::exchange {

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
enum class Kind : std::uint8_t { Limit = 0, Market = 1 };
enum class Tif : std::uint8_t { Day = 0, Ioc = 1 };
enum class Reject : std::uint8_t { None = 0, UnknownInstrument, BadQuantity, BadPrice, BookFull, UnknownOrder };

using OrderId = std::uint64_t;
using Price = std::uint32_t;
using Qty = std::uint32_t;
using Instrument = std::uint16_t;

struct InstrumentSpec {
    Price min_price = 100;        // lowest price on the grid
    Price tick = 100;             // grid step (100 = one cent in ITCH units)
    std::uint32_t levels = 8192;  // prices min_price .. min_price + (levels - 1) x tick
};

struct NewOrder {
    Instrument instrument = 0;
    Side side = Side::Buy;
    Kind kind = Kind::Limit;
    Tif tif = Tif::Day;
    Price price = 0;              // ignored for market orders
    Qty qty = 0;
    std::uint32_t owner = 0;      // session / participant, echoed in every report
    std::uint64_t user_ref = 0;   // the owner's own reference (e.g. an OUCH token), echoed
};

struct Trade {
    Instrument instrument;
    Side aggressor;               // side of the incoming (taking) order
    Price price;                  // the resting order's price
    Qty qty;
    std::uint64_t match;          // match number, unique per engine
    OrderId maker, taker;
    std::uint32_t maker_owner, taker_owner;
    std::uint64_t maker_user_ref, taker_user_ref;
    Qty maker_leaves;             // the resting order's open quantity after this fill (0: gone)
};

struct Resting {                  // an order (or the rest of one) entering the book: ITCH 'A'
    OrderId id;
    Instrument instrument;
    Side side;
    Price price;
    Qty qty;
    std::uint32_t owner;
    std::uint64_t user_ref;
};

struct Result {
    Reject reject = Reject::None;
    OrderId id = 0;               // the new order's id (also when nothing rests)
    Qty filled = 0;
    Qty rested = 0;               // put on the book (day limit orders)
    Qty expired = 0;              // cancelled because IOC or market, or no liquidity left
};

// Every callback is optional: derive from NullSink and override what you need.
struct NullSink {
    void on_trade(const Trade&) {}
    void on_rest(const Resting&) {}
    // Part or all of a resting order cancelled; leaves = open quantity after (0: gone).
    void on_cancel(OrderId, Instrument, Qty /*cancelled*/, Qty /*leaves*/) {}
    // A resting order replaced by a new resting one (ITCH 'U'); the new one is described.
    void on_replace(OrderId /*old_id*/, const Resting&) {}
};

template <class Sink = NullSink>
class MatchingEngine {
public:
    static constexpr std::uint32_t kNil = ~0u;

    // `capacity`: most live resting orders at once, across all instruments (rounded up to
    // a power of two, at most 2^24).
    explicit MatchingEngine(const std::vector<InstrumentSpec>& instruments, std::size_t capacity = 1u << 20, Sink sink = {})
        : sink_(std::move(sink)) {
        std::size_t cap = 1024;
        while (cap < capacity) cap <<= 1;
        if (cap > (std::size_t{1} << kMaxSlotBits)) throw std::invalid_argument("matching engine: capacity above 2^24");
        slot_bits_ = static_cast<unsigned>(std::countr_zero(cap));
        gen_limit_ = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::uint64_t{1} << (kIdBits - slot_bits_), std::uint64_t{1} << 31));
        nodes_.resize(cap);
        refs_.resize(cap);
        gen_.assign(cap, 1);
        free_.reserve(cap);
        for (std::size_t i = cap; i-- > 0;) free_.push_back(static_cast<std::uint32_t>(i));
        books_.reserve(instruments.size());
        for (const auto& s : instruments) {
            if (s.tick == 0 || s.levels == 0 || s.levels > (1u << 24) ||
                std::uint64_t{s.min_price} + std::uint64_t{s.levels - 1} * s.tick > 0xFFFF'FFFFull)
                throw std::invalid_argument("matching engine: bad instrument grid");
            books_.emplace_back(s);
        }
    }

    Result submit(const NewOrder& o) {
        Result r;
        if (o.instrument >= books_.size()) [[unlikely]]
            return reject(r, Reject::UnknownInstrument);
        if (o.qty == 0) [[unlikely]]
            return reject(r, Reject::BadQuantity);
        Book& b = books_[o.instrument];
        std::uint32_t lvl;
        if (o.kind == Kind::Limit) {
            if (!b.level_of(o.price, lvl)) [[unlikely]]
                return reject(r, Reject::BadPrice);
        } else {
            lvl = o.side == Side::Buy ? b.spec.levels - 1 : 0;  // a market order crosses every level
        }
        // A day limit order may rest, so it gets its pool slot (and so its id) now: its fills
        // and its resting part carry the same id. IOC and market orders never rest and take
        // ids outside the pool's (top bit set).
        const bool rests = o.kind == Kind::Limit && o.tif == Tif::Day;
        std::uint32_t k = kNil;
        if (rests) {
            if (free_.empty()) [[unlikely]]
                return reject(r, Reject::BookFull);
            k = free_.back();
            free_.pop_back();
            r.id = (static_cast<OrderId>(gen_[k]) << slot_bits_) | k;
        } else {
            r.id = next_id_++ | kTakerBit;
        }
        Qty left = o.qty;
        if (o.side == Side::Buy) left = sweep<Side::Sell>(b, o, lvl, left, r.id);
        else left = sweep<Side::Buy>(b, o, lvl, left, r.id);
        r.filled = o.qty - left;
        if (!rests) {
            r.expired = left;
            return r;
        }
        if (left == 0) {  // filled in full: the slot goes back, its id is never reused
            release(k);
            return r;
        }
        place(b, k, r.id, o.instrument, o.side, lvl, left, o.owner, o.user_ref);
        r.rested = left;
        sink_.on_rest(Resting{r.id, o.instrument, o.side, b.price_of(lvl), left, o.owner, o.user_ref});
        return r;
    }

    // Cancel `qty` of a resting order (0 or more than it has: all of it). A partial cancel
    // keeps the order's place in the queue. Returns the quantity cancelled (0: unknown id).
    Qty cancel(OrderId id, Qty qty = 0) {
        Node* n = find(id);
        if (!n) [[unlikely]]
            return 0;
        Book& b = books_[n->instrument];
        const Instrument ins = n->instrument;
        if (qty == 0 || qty >= n->qty) {
            const Qty all = n->qty;
            remove(b, *n);
            sink_.on_cancel(id, ins, all, 0);
            return all;
        }
        n->qty -= qty;
        side(b, n->side).levels[n->level].qty -= qty;
        sink_.on_cancel(id, ins, qty, n->qty);
        return qty;
    }

    // Replace a resting order with a new one at `price` for `qty`: a new id at the back of
    // the new price's queue. If the new price is marketable, the old order is cancelled and
    // the new one trades as a fresh limit order (the rest rests). Unknown id: rejected.
    Result replace(OrderId id, Price price, Qty qty) {
        Result r;
        Node* n = find(id);
        if (!n) [[unlikely]]
            return reject(r, Reject::UnknownOrder);
        if (qty == 0) [[unlikely]]
            return reject(r, Reject::BadQuantity);
        Book& b = books_[n->instrument];
        std::uint32_t lvl;
        if (!b.level_of(price, lvl)) [[unlikely]]
            return reject(r, Reject::BadPrice);
        const NewOrder o{n->instrument, n->side, Kind::Limit, Tif::Day, price, qty, n->owner, refs_[slot_of(id)]};
        const bool marketable = o.side == Side::Buy ? (b.asks.best != kNone && lvl >= std::uint32_t(b.asks.best))
                                                    : (b.bids.best != kNone && lvl <= std::uint32_t(b.bids.best));
        if (marketable) {
            const Qty all = n->qty;
            remove(b, *n);
            sink_.on_cancel(id, o.instrument, all, 0);
            return submit(o);
        }
        remove(b, *n);
        r.id = insert(b, o.instrument, o.side, lvl, qty, o.owner, o.user_ref);
        r.rested = qty;
        sink_.on_replace(id, Resting{r.id, o.instrument, o.side, price, qty, o.owner, o.user_ref});
        return r;
    }

    // --- Book state ------------------------------------------------------------------
    bool has_bid(Instrument i) const { return books_[i].bids.best != kNone; }
    bool has_ask(Instrument i) const { return books_[i].asks.best != kNone; }
    Price best_bid(Instrument i) const { return books_[i].price_of(static_cast<std::uint32_t>(books_[i].bids.best)); }
    Price best_ask(Instrument i) const { return books_[i].price_of(static_cast<std::uint32_t>(books_[i].asks.best)); }
    // Open quantity and number of orders at a price (0, 0 if none or off the grid).
    std::uint64_t depth(Instrument i, Side s, Price p, std::uint32_t* orders = nullptr) const {
        const Book& b = books_[i];
        std::uint32_t lvl;
        if (!b.level_of(p, lvl)) return 0;
        const Level& l = side(b, s).levels[lvl];
        if (orders) *orders = l.count;
        return l.qty;
    }
    // Resting orders at a price in time priority (tests and snapshots; not on the hot path).
    template <class F>
    void for_each_at(Instrument i, Side s, Price p, F&& f) const {
        const Book& b = books_[i];
        std::uint32_t lvl;
        if (!b.level_of(p, lvl)) return;
        for (std::uint32_t k = side(b, s).levels[lvl].head; k != kNil; k = nodes_[k].next) f(nodes_[k].id, nodes_[k].qty);
    }
    // Every non-empty level of a side, best first: f(price, qty, orders).
    template <class F>
    void for_each_level(Instrument i, Side s, F&& f) const {
        const Book& b = books_[i];
        const SideBook& sb = side(b, s);
        for (int k = sb.best; k != kNone; k = s == Side::Buy ? sb.next_below(k) : sb.next_above(k))
            f(b.price_of(static_cast<std::uint32_t>(k)), sb.levels[k].qty, sb.levels[k].count);
    }
    bool live(OrderId id) const { return const_cast<MatchingEngine*>(this)->find(id) != nullptr; }
    Qty open_qty(OrderId id) const {
        const Node* n = const_cast<MatchingEngine*>(this)->find(id);
        return n ? n->qty : 0;
    }
    std::size_t resting() const { return nodes_.size() - free_.size(); }
    std::size_t capacity() const { return nodes_.size(); }
    std::size_t instruments() const { return books_.size(); }
    const InstrumentSpec& spec(Instrument i) const { return books_[i].spec; }
    std::uint64_t matches() const { return match_ - 1; }
    Sink& sink() { return sink_; }
    const Sink& sink() const { return sink_; }

private:
    static constexpr unsigned kMaxSlotBits = 24;
    // Resting order ids stay below 2^47, so they fit the ITCH order reference as exchanges
    // issue it (and as itch::OrderTable stores it): the generation wraps after
    // min(2^(47 - slot bits), 2^31) reuses of one slot (2^27 with a million slots), far
    // more than a trading day uses.
    static constexpr unsigned kIdBits = 47;
    static constexpr int kNone = -1;
    static constexpr OrderId kTakerBit = OrderId{1} << 63;  // ids of orders that never rested

    struct Node {                     // 32 bytes
        OrderId id;                   // 0: free
        std::uint32_t prev, next;     // FIFO at the level
        Qty qty;                      // open
        std::uint32_t level;          // index in the side's grid
        Instrument instrument;
        Side side;
        std::uint8_t pad;
        std::uint32_t owner;
    };
    static_assert(sizeof(Node) == 32);

    struct Level {
        std::uint32_t head = kNil, tail = kNil;
        std::uint32_t count = 0;
        std::uint64_t qty = 0;
    };

    struct SideBook {
        std::vector<Level> levels;
        std::vector<std::uint64_t> bits;     // a bit per level: non-empty
        std::vector<std::uint64_t> summary;  // a bit per word of `bits`: that word is non-zero
        int best = kNone;

        explicit SideBook(std::uint32_t n) : levels(n), bits((n + 63) / 64), summary((bits.size() + 63) / 64) {}
        void set(std::uint32_t i) {
            bits[i >> 6] |= 1ull << (i & 63);
            summary[i >> 12] |= 1ull << ((i >> 6) & 63);
        }
        void clear(std::uint32_t i) {
            std::uint64_t& w = bits[i >> 6];
            w &= ~(1ull << (i & 63));
            if (!w) summary[i >> 12] &= ~(1ull << ((i >> 6) & 63));
        }
        // Highest non-empty level below i (bids, after the best empties), or kNone.
        int next_below(int i) const {
            if (i <= 0) return kNone;
            const std::uint32_t j = static_cast<std::uint32_t>(i - 1);
            std::uint32_t wi = j >> 6;
            const std::uint64_t w = bits[wi] & (~0ull >> (63 - (j & 63)));
            if (w) return static_cast<int>((wi << 6) | (63 - std::countl_zero(w)));
            if (wi == 0) return kNone;
            --wi;  // the nearest non-empty word at or below wi
            std::uint32_t si = wi >> 6;
            std::uint64_t s = summary[si] & (~0ull >> (63 - (wi & 63)));
            while (!s) {
                if (si == 0) return kNone;
                s = summary[--si];
            }
            wi = (si << 6) | (63 - static_cast<std::uint32_t>(std::countl_zero(s)));
            return static_cast<int>((wi << 6) | (63 - std::countl_zero(bits[wi])));
        }
        // Lowest non-empty level above i (asks, after the best empties), or kNone.
        int next_above(int i) const {
            const std::uint32_t j = static_cast<std::uint32_t>(i + 1);
            if (j >= levels.size()) return kNone;
            std::uint32_t wi = j >> 6;
            const std::uint64_t w = bits[wi] & (~0ull << (j & 63));
            if (w) return static_cast<int>((wi << 6) | std::countr_zero(w));
            ++wi;
            if (wi >= bits.size()) return kNone;
            std::uint32_t si = wi >> 6;
            std::uint64_t s = summary[si] & (~0ull << (wi & 63));
            while (!s) {
                if (++si >= summary.size()) return kNone;
                s = summary[si];
            }
            wi = (si << 6) | static_cast<std::uint32_t>(std::countr_zero(s));
            return static_cast<int>((wi << 6) | std::countr_zero(bits[wi]));
        }
    };

    struct Book {
        InstrumentSpec spec;
        SideBook bids, asks;
        explicit Book(const InstrumentSpec& s) : spec(s), bids(s.levels), asks(s.levels) {}
        bool level_of(Price p, std::uint32_t& lvl) const {
            if (p < spec.min_price) return false;
            const std::uint32_t d = p - spec.min_price;
            lvl = d / spec.tick;
            return lvl < spec.levels && lvl * spec.tick == d;
        }
        Price price_of(std::uint32_t lvl) const { return spec.min_price + lvl * spec.tick; }
    };

    static SideBook& side(Book& b, Side s) { return s == Side::Buy ? b.bids : b.asks; }
    static const SideBook& side(const Book& b, Side s) { return s == Side::Buy ? b.bids : b.asks; }
    std::uint32_t slot_of(OrderId id) const { return static_cast<std::uint32_t>(id & ((OrderId{1} << slot_bits_) - 1)); }

    Node* find(OrderId id) {
        if (id & kTakerBit) return nullptr;
        const std::uint32_t s = slot_of(id);
        Node& n = nodes_[s];
        return n.id == id && id != 0 ? &n : nullptr;
    }

    static Result& reject(Result& r, Reject why) {
        r.reject = why;
        return r;
    }

    // Take liquidity from the opposite side `Opp` up to level `lim` (inclusive for the
    // incoming side's limit); returns the quantity left.
    template <Side Opp>
    Qty sweep(Book& b, const NewOrder& o, std::uint32_t lim, Qty left, OrderId taker) {
        SideBook& sb = side(b, Opp);
        while (left && sb.best != kNone) {
            const std::uint32_t lvl = static_cast<std::uint32_t>(sb.best);
            if constexpr (Opp == Side::Sell) {
                if (lvl > lim) break;
            } else {
                if (lvl < lim) break;
            }
            Level& L = sb.levels[lvl];
            const Price px = b.price_of(lvl);
            while (left && L.head != kNil) {
                Node& m = nodes_[L.head];
                const Qty f = left < m.qty ? left : m.qty;
                m.qty -= f;
                L.qty -= f;
                left -= f;
                sink_.on_trade(Trade{o.instrument, o.side, px, f, match_++, m.id, taker, m.owner, o.owner,
                                     refs_[L.head], o.user_ref, m.qty});
                if (m.qty == 0) {
                    const std::uint32_t k = L.head;
                    L.head = m.next;
                    if (L.head != kNil) nodes_[L.head].prev = kNil;
                    else L.tail = kNil;
                    --L.count;
                    release(k);
                }
            }
            if (L.head == kNil) {
                sb.clear(lvl);
                sb.best = Opp == Side::Sell ? sb.next_above(sb.best) : sb.next_below(sb.best);
            }
        }
        return left;
    }

    OrderId insert(Book& b, Instrument ins, Side s, std::uint32_t lvl, Qty qty, std::uint32_t owner, std::uint64_t ref) {
        const std::uint32_t k = free_.back();
        free_.pop_back();
        const OrderId id = (static_cast<OrderId>(gen_[k]) << slot_bits_) | k;
        place(b, k, id, ins, s, lvl, qty, owner, ref);
        return id;
    }

    void place(Book& b, std::uint32_t k, OrderId id, Instrument ins, Side s, std::uint32_t lvl, Qty qty,
               std::uint32_t owner, std::uint64_t ref) {
        SideBook& sb = side(b, s);
        Level& L = sb.levels[lvl];
        nodes_[k] = Node{id, L.tail, kNil, qty, lvl, ins, s, 0, owner};
        refs_[k] = ref;
        if (L.tail != kNil) nodes_[L.tail].next = k;
        else L.head = k;
        L.tail = k;
        ++L.count;
        L.qty += qty;
        if (L.count == 1) {
            sb.set(lvl);
            if (sb.best == kNone || (s == Side::Buy ? int(lvl) > sb.best : int(lvl) < sb.best)) sb.best = int(lvl);
        }
    }

    void remove(Book& b, Node& n) {
        SideBook& sb = side(b, n.side);
        Level& L = sb.levels[n.level];
        const std::uint32_t k = static_cast<std::uint32_t>(&n - nodes_.data());
        if (n.prev != kNil) nodes_[n.prev].next = n.next;
        else L.head = n.next;
        if (n.next != kNil) nodes_[n.next].prev = n.prev;
        else L.tail = n.prev;
        --L.count;
        L.qty -= n.qty;
        const std::uint32_t lvl = n.level;
        const Side s = n.side;
        release(k);
        if (L.count == 0) {
            sb.clear(lvl);
            if (int(lvl) == sb.best) sb.best = s == Side::Buy ? sb.next_below(int(lvl)) : sb.next_above(int(lvl));
        }
    }

    void release(std::uint32_t k) {
        nodes_[k].id = 0;
        if (++gen_[k] >= gen_limit_) gen_[k] = 1;  // ids stay below 2^47 (below)
        free_.push_back(k);
    }

    Sink sink_;
    std::vector<Book> books_;
    std::vector<Node> nodes_;
    std::vector<std::uint64_t> refs_;     // owner's reference per slot (cold: reports only)
    std::vector<std::uint32_t> gen_;
    std::vector<std::uint32_t> free_;
    unsigned slot_bits_ = 20;
    std::uint32_t gen_limit_ = 1u << 27;
    std::uint64_t next_id_ = 1;            // taker ids (orders that never rest)
    std::uint64_t match_ = 1;
};

}  // namespace cpeed::exchange

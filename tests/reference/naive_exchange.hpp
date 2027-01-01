#pragma once
// A matching engine that is obviously correct, to check exchange::MatchingEngine against
// (tests/test_exchange.cpp, fuzz/fuzz_exchange.cpp, cpeed_exchange --check): each side a
// std::map of price -> std::deque of orders in arrival order, and a hash map from order id
// to where the order rests; a cancel scans its price's queue. This is the textbook design,
// so cpeed_exchange also times it as the baseline. It does not assign order ids: it is
// told the ids the engine gave, and checks everything else.
#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <unordered_map>
#include <vector>
#include "cpeed/exchange/matching_engine.hpp"

namespace cpeed::reference {

using exchange::InstrumentSpec;
using exchange::Instrument;
using exchange::Kind;
using exchange::NewOrder;
using exchange::OrderId;
using exchange::Price;
using exchange::Qty;
using exchange::Reject;
using exchange::Side;
using exchange::Tif;

class NaiveExchange {
public:
    struct Order {
        OrderId id;
        Qty qty;
        std::uint32_t owner;
        std::uint64_t ref;
    };
    struct Fill {
        OrderId maker;
        Price price;
        Qty qty;
        Qty maker_leaves;
        std::uint32_t maker_owner;
        std::uint64_t maker_ref;
    };
    struct Book {
        std::map<Price, std::deque<Order>> bids, asks;
    };

    NaiveExchange(std::vector<InstrumentSpec> specs, std::size_t capacity) : specs_(std::move(specs)), books_(specs_.size()) {
        cap_ = 1024;
        while (cap_ < capacity) cap_ <<= 1;
    }

    bool valid_price(Instrument i, Price p) const {
        const auto& s = specs_[i];
        return p >= s.min_price && (p - s.min_price) % s.tick == 0 && (p - s.min_price) / s.tick < s.levels;
    }
    std::size_t live() const { return live_; }
    std::size_t capacity() const { return cap_; }
    std::size_t instruments() const { return specs_.size(); }
    Book& book(Instrument i) { return books_[i]; }

    // Matches an incoming order; returns its fills in order; `left` is what remains.
    std::vector<Fill> take(const NewOrder& o, Qty& left) {
        std::vector<Fill> fills;
        left = o.qty;
        Book& b = books_[o.instrument];
        while (left) {
            if (o.side == Side::Buy) {
                if (b.asks.empty()) break;
                auto it = b.asks.begin();
                if (o.kind == Kind::Limit && it->first > o.price) break;
                if (!fill_level(it->first, it->second, left, fills)) b.asks.erase(it);
            } else {
                if (b.bids.empty()) break;
                auto it = std::prev(b.bids.end());
                if (o.kind == Kind::Limit && it->first < o.price) break;
                if (!fill_level(it->first, it->second, left, fills)) b.bids.erase(it);
            }
        }
        return fills;
    }

    void rest(Instrument i, Side s, Price p, OrderId id, Qty qty, std::uint32_t owner, std::uint64_t ref) {
        (s == Side::Buy ? books_[i].bids : books_[i].asks)[p].push_back({id, qty, owner, ref});
        where_[id] = Loc{i, s, p};
        ++live_;
    }

    // Where an order rests: instrument, side, price, or false.
    bool locate(OrderId id, Instrument& ins, Side& side, Price& px, Qty& qty) {
        const Order* o = order(id);
        if (!o) return false;
        const Loc& l = where_.find(id)->second;
        ins = l.ins;
        side = l.side;
        px = l.price;
        qty = o->qty;
        return true;
    }

    Qty cancel(OrderId id, Qty qty) {
        const auto w = where_.find(id);
        if (w == where_.end()) return 0;
        const Loc l = w->second;
        auto& side = l.side == Side::Buy ? books_[l.ins].bids : books_[l.ins].asks;
        const auto it = side.find(l.price);
        for (auto o = it->second.begin(); o != it->second.end(); ++o)
            if (o->id == id) {
                if (qty == 0 || qty >= o->qty) {
                    const Qty all = o->qty;
                    it->second.erase(o);
                    if (it->second.empty()) side.erase(it);
                    where_.erase(w);
                    --live_;
                    return all;
                }
                o->qty -= qty;
                return qty;
            }
        return 0;
    }

    // The resting order with this id, or null.
    const Order* order(OrderId id) const {
        const auto w = where_.find(id);
        if (w == where_.end()) return nullptr;
        const Loc& l = w->second;
        const auto& side = l.side == Side::Buy ? books_[l.ins].bids : books_[l.ins].asks;
        for (const auto& o : side.find(l.price)->second)
            if (o.id == id) return &o;
        return nullptr;
    }

private:
    // Fills from one level in arrival order; false if the level is now empty.
    bool fill_level(Price px, std::deque<Order>& q, Qty& left, std::vector<Fill>& fills) {
        while (left && !q.empty()) {
            Order& m = q.front();
            const Qty f = std::min(left, m.qty);
            m.qty -= f;
            left -= f;
            fills.push_back({m.id, px, f, m.qty, m.owner, m.ref});
            if (m.qty == 0) {
                where_.erase(m.id);
                q.pop_front();
                --live_;
            }
        }
        return !q.empty();
    }

    struct Loc {
        Instrument ins;
        Side side;
        Price price;
    };
    std::vector<InstrumentSpec> specs_;
    std::vector<Book> books_;
    std::unordered_map<OrderId, Loc> where_;
    std::size_t cap_ = 1024, live_ = 0;
};

}  // namespace cpeed::reference

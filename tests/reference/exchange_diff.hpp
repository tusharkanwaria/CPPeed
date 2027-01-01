#pragma once
// Runs exchange::MatchingEngine and reference::NaiveExchange side by side on the same
// commands and counts every difference: fills (maker, price, size, what the maker has
// left, owners, references, match numbers), orders rested, cancels, replaces, rejects, and
// the full depth of every book. Also reads the engine's ITCH output back through
// itch::MarketBooks and compares those books with the engine's. Used by
// tests/test_exchange.cpp (random commands) and fuzz/fuzz_exchange.cpp (fuzzer bytes).
#include <memory>
#include <tuple>
#include <utility>
#include <vector>
#include "cpeed/exchange/itch_out.hpp"
#include "cpeed/exchange/matching_engine.hpp"
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "reference/naive_exchange.hpp"

namespace cpeed::reference {

using exchange::ItchOut;
using exchange::MatchingEngine;
using exchange::Resting;
using exchange::Result;
using exchange::Trade;

// Records every event, and writes ITCH as it goes.
struct Recorder : ItchOut {
    struct Cancel {
        OrderId id;
        Instrument ins;
        Qty cancelled, leaves;
    };
    std::vector<Trade> trades;
    std::vector<Resting> rests;
    std::vector<Cancel> cancels;
    std::vector<std::pair<OrderId, Resting>> replaces;

    void on_trade(const Trade& t) {
        ItchOut::on_trade(t);
        trades.push_back(t);
    }
    void on_rest(const Resting& r) {
        ItchOut::on_rest(r);
        rests.push_back(r);
    }
    void on_cancel(OrderId id, Instrument i, Qty c, Qty l) {
        ItchOut::on_cancel(id, i, c, l);
        cancels.push_back({id, i, c, l});
    }
    void on_replace(OrderId old_id, const Resting& r) {
        ItchOut::on_replace(old_id, r);
        replaces.emplace_back(old_id, r);
    }
    void clear() {
        trades.clear();
        rests.clear();
        cancels.clear();
        replaces.clear();
    }
};

struct Command {
    enum class Type : std::uint8_t { New, Cancel, Replace } type = Type::New;
    NewOrder order{};  // New
    OrderId id = 0;    // Cancel, Replace
    Price price = 0;   // Replace
    Qty qty = 0;       // Cancel (0: all), Replace
};

class ExchangeDiff {
public:
    using Engine = MatchingEngine<Recorder>;
    using Levels = std::vector<std::tuple<Price, std::uint64_t, std::uint32_t>>;

    ExchangeDiff(const std::vector<InstrumentSpec>& specs, std::size_t capacity)
        : e(specs, capacity), n(specs, capacity), specs_(specs) {
        e.sink().start(specs.size());
    }

    Engine e;
    NaiveExchange n;
    std::vector<OrderId> ids;  // every id that has rested, live or not
    std::uint64_t fills = 0, rests = 0, rejects = 0, book_full = 0;

    // Applies one command to both and returns the number of differences.
    int apply(const Command& c) {
        e.sink().clear();
        e.sink().timestamp += 1000;
        switch (c.type) {
            case Command::Type::New: return submit(c.order);
            case Command::Type::Cancel: return cancel(c.id, c.qty);
            case Command::Type::Replace: return replace(c.id, c.price, c.qty);
        }
        return 1;
    }

    // Both sides of every book, level by level from the best; with `queues`, also the
    // order of the queue at every level.
    bool same_books(bool queues) {
        if (e.resting() != n.live()) return false;
        for (std::size_t k = 0; k < e.instruments(); ++k)
            for (Side s : {Side::Buy, Side::Sell}) {
                const auto i = static_cast<Instrument>(k);
                auto& side = s == Side::Buy ? n.book(i).bids : n.book(i).asks;
                Levels want, got;
                auto add = [&](Price p, const std::deque<NaiveExchange::Order>& q) {
                    std::uint64_t total = 0;
                    for (auto& o : q) total += o.qty;
                    want.emplace_back(p, total, static_cast<std::uint32_t>(q.size()));
                };
                if (s == Side::Buy)
                    for (auto it = side.rbegin(); it != side.rend(); ++it) add(it->first, it->second);
                else
                    for (auto& [p, q] : side) add(p, q);
                e.for_each_level(i, s, [&](Price p, std::uint64_t q, std::uint32_t k) { got.emplace_back(p, q, k); });
                if (want != got) return false;
                if ((s == Side::Buy ? e.has_bid(i) : e.has_ask(i)) != !want.empty()) return false;
                if (!want.empty() && (s == Side::Buy ? e.best_bid(i) : e.best_ask(i)) != std::get<0>(want[0])) return false;
                if (queues)
                    for (auto& [p, q] : side) {
                        std::vector<std::pair<OrderId, Qty>> a, b;
                        for (auto& o : q) {
                            a.emplace_back(o.id, o.qty);
                            if (!e.live(o.id) || e.open_qty(o.id) != o.qty) return false;
                        }
                        e.for_each_at(i, s, p, [&](OrderId id, Qty k) { b.emplace_back(id, k); });
                        if (a != b) return false;
                    }
            }
        return true;
    }

    // Reads the ITCH the engine has written since the last call into `books` and compares
    // every level of every book with the engine's.
    bool itch_matches(itch::MarketBooks<>& books, std::size_t& consumed) const {
        const auto& bytes = e.sink().out;
        itch::FrameCursor cur(bytes.data() + consumed, bytes.size() - consumed);
        const std::byte* m;
        std::size_t len;
        while (cur.next(m, len)) itch::dispatch(m, len, books);
        consumed = bytes.size();
        const auto& st = books.stats();
        if (st.unknown_ref || st.missing_level || st.duplicate_ref) return false;
        for (std::size_t k = 0; k < e.instruments(); ++k) {
            const auto i = static_cast<Instrument>(k);
            const itch::Book& b = books.book(static_cast<std::uint16_t>(k + 1));
            for (Side s : {Side::Buy, Side::Sell}) {
                Levels want, got;
                e.for_each_level(i, s, [&](Price p, std::uint64_t q, std::uint32_t k) { want.emplace_back(p, q, k); });
                auto read = [&](const auto& ladder) {
                    for (std::size_t k = 0; k < ladder.depth(); ++k) {
                        const auto& l = ladder.level(k);
                        got.emplace_back(l.price, l.shares, l.orders);
                    }
                };
                if (s == Side::Buy) read(b.bids);
                else read(b.asks);
                if (want != got) return false;
            }
        }
        return true;
    }

private:
    bool same_fills(const std::vector<NaiveExchange::Fill>& want, const NewOrder& o, OrderId taker) {
        const auto& got = e.sink().trades;
        if (want.size() != got.size()) return false;
        for (std::size_t k = 0; k < want.size(); ++k) {
            const Trade& t = got[k];
            const auto& w = want[k];
            if (t.maker != w.maker || t.price != w.price || t.qty != w.qty || t.maker_leaves != w.maker_leaves ||
                t.maker_owner != w.maker_owner || t.maker_user_ref != w.maker_ref || t.taker != taker ||
                t.aggressor != o.side || t.instrument != o.instrument || t.taker_owner != o.owner ||
                t.taker_user_ref != o.user_ref || t.match != ++match_)
                return false;
        }
        fills += want.size();
        return true;
    }

    int submit(const NewOrder& o) {
        const Result r = e.submit(o);
        Reject why = Reject::None;
        if (o.instrument >= n.instruments()) why = Reject::UnknownInstrument;
        else if (o.qty == 0) why = Reject::BadQuantity;
        else if (o.kind == Kind::Limit && !n.valid_price(o.instrument, o.price)) why = Reject::BadPrice;
        else if (o.kind == Kind::Limit && o.tif == Tif::Day && n.live() == n.capacity()) why = Reject::BookFull;
        if (why != Reject::None) {
            ++rejects;
            book_full += why == Reject::BookFull;
            return (r.reject != why) + !e.sink().trades.empty() + !e.sink().rests.empty();
        }
        Qty left;
        const auto want = n.take(o, left);
        int d = (r.reject != Reject::None) + !same_fills(want, o, r.id) + (r.filled != o.qty - left);
        const bool rest_now = o.kind == Kind::Limit && o.tif == Tif::Day && left > 0;
        if (rest_now) {
            n.rest(o.instrument, o.side, o.price, r.id, left, o.owner, o.user_ref);
            ids.push_back(r.id);
            ++rests;
            const auto& rs = e.sink().rests;
            d += r.rested != left || r.expired != 0 || rs.size() != 1 || rs[0].id != r.id || rs[0].qty != left ||
                 rs[0].price != o.price || rs[0].side != o.side || rs[0].owner != o.owner || rs[0].user_ref != o.user_ref;
        } else {
            d += r.rested != 0 || r.expired != left || !e.sink().rests.empty();
            if (o.kind == Kind::Limit && o.tif == Tif::Day) ids.push_back(r.id);  // filled in full: its id is stale now
        }
        return d + !e.sink().cancels.empty();
    }

    int cancel(OrderId id, Qty q) {
        const NaiveExchange::Order* o = n.order(id);
        const Qty before = o ? o->qty : 0;
        const Qty want = n.cancel(id, q);
        const Qty got = e.cancel(id, q);
        int d = want != got;
        const auto& cs = e.sink().cancels;
        if (want) d += cs.size() != 1 || cs[0].id != id || cs[0].cancelled != want || cs[0].leaves != before - want;
        else d += !cs.empty();
        return d + (e.live(id) != (n.order(id) != nullptr));
    }

    int replace(OrderId id, Price np, Qty nq) {
        const Result r = e.replace(id, np, nq);
        const NaiveExchange::Order* found = n.order(id);
        Instrument oi;
        Side os;
        Price op;
        Qty oq;
        if (!found || !n.locate(id, oi, os, op, oq)) return r.reject != Reject::UnknownOrder;
        if (nq == 0) return r.reject != Reject::BadQuantity;
        if (!n.valid_price(oi, np)) return r.reject != Reject::BadPrice;
        const std::uint32_t owner = found->owner;
        const std::uint64_t ref = found->ref;
        auto& b = n.book(oi);
        const bool marketable = os == Side::Buy ? (!b.asks.empty() && np >= b.asks.begin()->first)
                                                : (!b.bids.empty() && np <= std::prev(b.bids.end())->first);
        n.cancel(id, 0);
        int d = r.reject != Reject::None || e.live(id);
        if (!marketable) {  // a new id at the back of the queue at the new price
            n.rest(oi, os, np, r.id, nq, owner, ref);
            ids.push_back(r.id);
            const auto& rp = e.sink().replaces;
            return d + (r.rested != nq || rp.size() != 1 || rp[0].first != id || rp[0].second.id != r.id ||
                        rp[0].second.qty != nq || rp[0].second.price != np || !e.sink().cancels.empty() ||
                        !e.sink().trades.empty());
        }
        // marketable: cancel, then a new order that trades first
        const NewOrder o{oi, os, Kind::Limit, Tif::Day, np, nq, owner, ref};
        Qty left;
        const auto want = n.take(o, left);
        const auto& cs = e.sink().cancels;
        d += cs.size() != 1 || cs[0].id != id || cs[0].leaves != 0 || cs[0].cancelled != oq;
        d += !same_fills(want, o, r.id) + !e.sink().replaces.empty();
        if (left) n.rest(oi, os, np, r.id, left, owner, ref);
        ids.push_back(r.id);
        return d + (r.rested != left) + (e.sink().rests.size() != (left ? 1u : 0u));
    }

    std::vector<InstrumentSpec> specs_;
    std::uint64_t match_ = 0;
};

}  // namespace cpeed::reference

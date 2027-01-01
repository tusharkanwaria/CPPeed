#pragma once
// The matching engine's public feed as NASDAQ TotalView-ITCH 5.0 (BinaryFILE framing: a
// 2-byte length before each message), so everything in CPPeed that reads ITCH (the feed
// handler, the full-market books, cpeed_itch, the MoldUDP64 publisher) reads the engine.
//
//   resting order or remainder -> 'A' add order (reference = the engine's order id)
//   fill against a resting one -> 'E' order executed (with the match number)
//   partial cancel             -> 'X' order cancel;  full cancel -> 'D' order delete
//   replace                    -> 'U' order replace (new reference, price and size)
// A taker's own side of a fill is not public (it never rested), as on NASDAQ. The
// instrument is the stock locate minus one; start() writes a stock directory message per
// instrument first.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "../itch/messages.hpp"
#include "../itch/parser.hpp"
#include "matching_engine.hpp"

namespace cpeed::exchange {

class ItchOut : public NullSink {
public:
    std::uint64_t timestamp = 0;  // ns since midnight: set before each command
    std::vector<std::byte> out;   // framed messages, appended

    // Stock directory and trading status (T: trading) for instruments 0..n-1, named
    // `prefix` + index.
    void start(std::size_t instruments, const std::string& prefix = "X") {
        prefix_ = prefix;
        for (std::size_t i = 0; i < instruments; ++i) {
            itch::StockDirectory d{};
            d.locate = static_cast<std::uint16_t>(i + 1);
            d.timestamp = timestamp;
            d.stock = itch::make_symbol(prefix + std::to_string(i));
            d.market_category = 'Q';
            d.financial_status = 'N';
            d.round_lot_size = 100;
            d.round_lots_only = 'N';
            d.issue_classification = 'C';
            d.issue_subtype = {'Z', ' '};
            d.authenticity = 'P';
            d.short_sale_threshold = 'N';
            d.ipo_flag = 'N';
            d.luld_tier = '1';
            d.etp_flag = 'N';
            emit(d);
            itch::StockTradingAction t{};
            t.locate = d.locate;
            t.timestamp = timestamp;
            t.stock = d.stock;
            t.state = 'T';
            t.reserved = ' ';
            t.reason = {' ', ' ', ' ', ' '};
            emit(t);
        }
    }

    void on_rest(const Resting& r) {
        itch::AddOrder a{};
        head(a, r.instrument);
        a.ref = r.id;
        a.side = r.side == Side::Buy ? 'B' : 'S';
        a.shares = r.qty;
        a.stock = symbol(r.instrument);
        a.price = r.price;
        emit(a);
    }
    void on_trade(const Trade& t) {
        itch::OrderExecuted e{};
        head(e, t.instrument);
        e.ref = t.maker;
        e.shares = t.qty;
        e.match = t.match;
        emit(e);
    }
    void on_cancel(OrderId id, Instrument ins, Qty cancelled, Qty leaves) {
        if (leaves == 0) {
            itch::OrderDelete d{};
            head(d, ins);
            d.ref = id;
            emit(d);
        } else {
            itch::OrderCancel c{};
            head(c, ins);
            c.ref = id;
            c.shares = cancelled;
            emit(c);
        }
    }
    void on_replace(OrderId old_id, const Resting& r) {
        itch::OrderReplace u{};
        head(u, r.instrument);
        u.old_ref = old_id;
        u.new_ref = r.id;
        u.shares = r.qty;
        u.price = r.price;
        emit(u);
    }

    std::size_t messages() const { return messages_; }

private:
    template <class M>
    void head(M& m, Instrument ins) const {
        m.locate = static_cast<std::uint16_t>(ins + 1);
        m.timestamp = timestamp;
    }
    itch::Symbol symbol(Instrument ins) {
        if (ins >= symbols_.size()) symbols_.resize(ins + 1u, itch::Symbol{});
        if (symbols_[ins][0] == 0) symbols_[ins] = itch::make_symbol(prefix_ + std::to_string(ins));
        return symbols_[ins];
    }
    template <class M>
    void emit(const M& m) {
        const std::size_t at = out.size();
        out.resize(at + 2 + M::kLength + 8);
        out.resize(at + itch::write_framed(m, out.data() + at));
        ++messages_;
    }

    std::vector<itch::Symbol> symbols_;
    std::string prefix_ = "X";
    std::size_t messages_ = 0;
};

}  // namespace cpeed::exchange

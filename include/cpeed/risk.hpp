#pragma once
#include "config.hpp"

namespace cpeed {

enum class RiskResult : std::uint8_t {
    Ok, Killed, OrderQty, Notional, PriceCollar, Position, SelfCross, Rate, kCount
};

struct RiskContext {
    Price mid{};
    Qty position{};
    Qty open_same_side{};
    bool has_own_opposite{false};
    Price own_opposite_price{};
    Nanos now{};
    // Per-instrument limits; 0 means use the global limit.
    Qty max_order_qty{};
    Qty max_position{};
    Price price_collar{};
};

// Every new order passes through here; there is no other path to the gateway.
// Cancels are never blocked.
//
// The order path evaluates every limit at once, as compares combined with bitwise OR and
// one branch, and with no division (the notional limit multiplies, with an overflow
// check). It executes more instructions than checking one limit at a time, but in fewer
// cycles: the buy/sell-dependent checks become conditional moves instead of branches that
// mispredict when sides alternate, and the 25-40 cycle divide is gone (docs/LATENCY.md).
// Only a rejected order pays for working out which limit it broke, in the original
// priority order, so the result is identical to checking one by one.
class PreTradeRisk {
public:
    explicit PreTradeRisk(const RiskLimits& l) : l_(l) {}

    RiskResult check(Side side, Price price, Qty qty, const RiskContext& c) {
        const Limits m = limits(c);
        const bool buy = side == Side::Buy;
        const Price away = price > c.mid ? price - c.mid : c.mid - price;
        const Qty signed_pos = buy ? c.position : -c.position;
        const bool self_cross = c.has_own_opposite & (buy ? price >= c.own_opposite_price : price <= c.own_opposite_price);
        // price * qty > max_notional, i.e. price > max_notional / qty, without the divide
        // (an overflowing product is over any limit).
        std::int64_t notional;
        const bool too_big = __builtin_mul_overflow(price, qty, &notional) || notional > l_.max_notional;
        const bool bad = killed_ | (qty <= 0) | (qty > m.qty) | (price <= 0) | too_big | (away > m.collar) |
                         (signed_pos + c.open_same_side + qty > m.position) | self_cross;
        if (bad) [[unlikely]]
            return reason(side, price, qty, c);
        if (c.now - window_start_ >= l_.rate_window) {
            window_start_ = c.now;
            sent_ = 0;
        }
        if (sent_ >= l_.max_orders_per_window) [[unlikely]]
            return RiskResult::Rate;
        ++sent_;
        return RiskResult::Ok;
    }

    void kill() { killed_ = true; }
    const RiskLimits& limits() const { return l_; }
    bool killed() const { return killed_; }
    std::int64_t max_loss() const { return l_.max_loss; }

private:
    struct Limits {
        Qty qty, position;
        Price collar;
    };
    Limits limits(const RiskContext& c) const {
        return {c.max_order_qty ? c.max_order_qty : l_.max_order_qty, c.max_position ? c.max_position : l_.max_position,
                c.price_collar ? c.price_collar : l_.price_collar};
    }

    // Which limit a rejected order broke, in priority order (cold path).
    [[gnu::noinline]] RiskResult reason(Side side, Price price, Qty qty, const RiskContext& c) const {
        if (killed_) return RiskResult::Killed;
        const Limits m = limits(c);
        if (qty <= 0 || qty > m.qty) return RiskResult::OrderQty;
        if (price <= 0 || price > l_.max_notional / qty) return RiskResult::Notional;
        const Price away = price > c.mid ? price - c.mid : c.mid - price;
        if (away > m.collar) return RiskResult::PriceCollar;
        const Qty signed_pos = side == Side::Buy ? c.position : -c.position;
        if (signed_pos + c.open_same_side + qty > m.position) return RiskResult::Position;
        return RiskResult::SelfCross;
    }

    RiskLimits l_;
    Nanos window_start_{0};
    std::uint32_t sent_{0};
    bool killed_{false};
};

}  // namespace cpeed

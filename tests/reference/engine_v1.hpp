#pragma once
// The pre-trade risk check and the binary feed handler as they were before the latency
// work, verbatim (renamed *V1): the reference the optimised versions are tested against.
#include <array>
#include <cstdint>
#include "cpeed/protocol.hpp"
#include "cpeed/risk.hpp"

namespace cpeed::reference {

class PreTradeRiskV1 {
public:
    explicit PreTradeRiskV1(const RiskLimits& l) : l_(l) {}

    RiskResult check(Side side, Price price, Qty qty, const RiskContext& c) {
        if (killed_) return RiskResult::Killed;
        const Qty max_qty = c.max_order_qty ? c.max_order_qty : l_.max_order_qty;
        const Qty max_pos = c.max_position ? c.max_position : l_.max_position;
        const Price collar = c.price_collar ? c.price_collar : l_.price_collar;
        if (qty <= 0 || qty > max_qty) return RiskResult::OrderQty;
        if (price <= 0 || price > l_.max_notional / qty) return RiskResult::Notional;
        const Price away = price > c.mid ? price - c.mid : c.mid - price;
        if (away > collar) return RiskResult::PriceCollar;
        const Qty signed_pos = side == Side::Buy ? c.position : -c.position;
        if (signed_pos + c.open_same_side + qty > max_pos) return RiskResult::Position;
        if (c.has_own_opposite &&
            (side == Side::Buy ? price >= c.own_opposite_price : price <= c.own_opposite_price))
            return RiskResult::SelfCross;
        if (c.now - window_start_ >= l_.rate_window) {
            window_start_ = c.now;
            sent_ = 0;
        }
        if (sent_ >= l_.max_orders_per_window) return RiskResult::Rate;
        ++sent_;
        return RiskResult::Ok;
    }

    void kill() { killed_ = true; }
    bool killed() const { return killed_; }
    std::int64_t max_loss() const { return l_.max_loss; }

private:
    RiskLimits l_;
    Nanos window_start_{0};
    std::uint32_t sent_{0};
    bool killed_{false};
};

class FeedHandlerV1 {
public:
    static constexpr std::uint64_t kWindow = 1024;
    static constexpr std::uint64_t kGapTolerance = 8;

    struct Stats {
        std::uint64_t delivered{}, duplicates{}, gaps{}, malformed{};
    };

    // Raw bytes from one multicast line.
    template <class Sink>
    void on_wire(const std::byte* p, std::size_t n, Sink&& sink) {
        InputEvent m;
        if (!wire::decode_md(p, n, m)) {
            ++stats_.malformed;
            return;
        }
        on_packet(m, sink);
    }

    // An already-decoded message from one line.
    template <class Sink>
    void on_packet(const InputEvent& m, Sink&& sink) {
        if (stale_) return;  // waiting for a snapshot
        if (m.seq < expected_) { ++stats_.duplicates; return; }
        if (m.seq - expected_ >= kGapTolerance) {
            declare_gap(m, sink);
            return;
        }
        auto& slot = pending_[m.seq % kWindow];
        if (slot.seq == m.seq) { ++stats_.duplicates; return; }
        slot = m;
        while (pending_[expected_ % kWindow].seq == expected_) {
            ++stats_.delivered;
            sink(pending_[expected_ % kWindow]);
            ++expected_;
        }
    }

    // Call once the snapshot (which includes everything up to last_seq) is applied.
    void recovered(std::uint64_t last_seq) {
        expected_ = last_seq + 1;
        pending_.fill({});
        stale_ = false;
    }

    bool stale() const { return stale_; }
    const Stats& stats() const { return stats_; }

private:
    template <class Sink>
    void declare_gap(const InputEvent& m, Sink&& sink) {
        stale_ = true;
        ++stats_.gaps;
        InputEvent e{};
        e.type = EventType::FeedStale;
        e.ts = m.ts;
        sink(e);
    }

    std::array<InputEvent, kWindow> pending_{};  // seq 0 = empty; real seqs start at 1
    std::uint64_t expected_{1};
    bool stale_{false};
    Stats stats_{};
};

}  // namespace cpeed::reference

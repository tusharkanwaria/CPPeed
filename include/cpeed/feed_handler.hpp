#pragma once
#include <array>
#include <cstdint>
#include "protocol.hpp"

namespace cpeed {

// A/B line arbitration: first copy of each sequence number wins, out-of-order
// messages are buffered, and a gap that does not fill triggers snapshot recovery.
class FeedHandler {
public:
    static constexpr std::uint64_t kWindow = 1024;
    static constexpr std::uint64_t kGapTolerance = 8;

    struct Stats {
        std::uint64_t delivered{}, duplicates{}, gaps{}, malformed{};
    };

    // Raw bytes from one multicast line. The sequence number is read straight from the
    // wire first: with two lines, half of all packets are the losing copy, and those are
    // dropped without decoding the rest of the message.
    template <class Sink>
    void on_wire(const std::byte* p, std::size_t n, Sink&& sink) {
        if (!wire::valid_md(p, n)) [[unlikely]] {
            ++stats_.malformed;
            return;
        }
        if (stale_) return;
        if (wire::md_seq(p) < expected_) {
            ++stats_.duplicates;
            return;
        }
        InputEvent m;
        wire::decode_md(p, n, m);
        on_packet(m, sink);
    }

    // An already-decoded message from one line.
    template <class Sink>
    void on_packet(const InputEvent& m, Sink&& sink) {
        if (stale_) return;  // waiting for a snapshot
        if (m.seq < expected_) { ++stats_.duplicates; return; }
        if (m.seq == expected_) [[likely]] {  // in order: deliver without buffering
            ++stats_.delivered;
            ++expected_;
            sink(m);
            drain(sink);
            return;
        }
        if (m.seq - expected_ >= kGapTolerance) {
            declare_gap(m, sink);
            return;
        }
        auto& slot = pending_[m.seq % kWindow];
        if (slot.seq == m.seq) { ++stats_.duplicates; return; }
        slot = m;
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
    // Deliver what was buffered behind a gap that has just filled.
    template <class Sink>
    void drain(Sink& sink) {
        while (pending_[expected_ % kWindow].seq == expected_) [[unlikely]] {
            ++stats_.delivered;
            sink(pending_[expected_ % kWindow]);
            ++expected_;
        }
    }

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

}  // namespace cpeed

#pragma once
// MoldUDP64, NASDAQ's framing for multicast market data (ITCH is carried in it).
//
//   Downstream packet: session(10) sequence(8, of the first message) count(2), then
//                      `count` message blocks of length(2) + data. count 0 = heartbeat,
//                      0xFFFF = end of session; both carry the next sequence number.
//   Request packet:    session(10) sequence(8) count(2), sent to the re-request server,
//                      which answers with ordinary downstream packets.
//
// The Receiver arbitrates any number of lines carrying the same stream (A/B feeds and
// retransmissions): the first copy of each sequence number wins, packets that arrive
// early are buffered, and a gap that the other line does not fill within the
// arbitration delay is re-requested.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include "../sys/endian.hpp"

namespace cpeed::mold {

using Session = std::array<char, 10>;
inline constexpr std::size_t kHeader = 20;
inline constexpr std::uint16_t kEndOfSession = 0xFFFF;
inline constexpr std::size_t kMaxPacket = 1500;

inline Session make_session(const char* s) {
    Session out;
    out.fill(' ');
    std::memcpy(out.data(), s, std::min<std::size_t>(std::strlen(s), 10));
    return out;
}

struct PacketView {
    Session session{};
    std::uint64_t seq{};
    std::uint16_t count{};
    const std::byte* blocks{};
    std::size_t blocks_len{};
    bool heartbeat() const { return count == 0; }
    bool end_of_session() const { return count == kEndOfSession; }
    std::uint16_t messages() const { return end_of_session() ? 0 : count; }
};

inline bool parse(const std::byte* p, std::size_t n, PacketView& v) {
    if (n < kHeader) return false;
    std::memcpy(v.session.data(), p, 10);
    v.seq = sys::load_be64(p + 10);
    v.count = sys::load_be16(p + 18);
    v.blocks = p + kHeader;
    v.blocks_len = n - kHeader;
    return true;
}

// Calls f(msg, len, seq) for each message block; false if the blocks are malformed
// (in which case nothing has been delivered: blocks are validated first).
template <class F>
inline bool for_each_message(const PacketView& v, F&& f) {
    const std::uint16_t count = v.messages();
    std::size_t off = 0;
    for (std::uint16_t k = 0; k < count; ++k) {
        if (v.blocks_len - off < 2) return false;
        const std::size_t len = sys::load_be16(v.blocks + off);
        if (v.blocks_len - off - 2 < len) return false;
        off += 2 + len;
    }
    off = 0;
    for (std::uint16_t k = 0; k < count; ++k) {
        const std::size_t len = sys::load_be16(v.blocks + off);
        f(v.blocks + off + 2, len, v.seq + k);
        off += 2 + len;
    }
    return true;
}

class PacketBuilder {
public:
    explicit PacketBuilder(Session s, std::size_t max_size = 1400) : session_(s), max_(std::min(max_size, kMaxPacket)) {}

    void begin(std::uint64_t seq) {
        std::memcpy(buf_.data(), session_.data(), 10);
        sys::store_be64(buf_.data() + 10, seq);
        size_ = kHeader;
        count_ = 0;
        write_count();
    }
    // False if the message does not fit: send the packet and begin a new one.
    bool add(const std::byte* msg, std::size_t len) {
        if (size_ + 2 + len > max_ || count_ == kEndOfSession - 1) return false;
        sys::store_be16(buf_.data() + size_, static_cast<std::uint16_t>(len));
        std::memcpy(buf_.data() + size_ + 2, msg, len);
        size_ += 2 + len;
        ++count_;
        write_count();
        return true;
    }
    void heartbeat(std::uint64_t next_seq) { begin(next_seq); }
    void end_of_session(std::uint64_t next_seq) {
        begin(next_seq);
        count_ = kEndOfSession;
        write_count();
    }

    const std::byte* data() const { return buf_.data(); }
    std::size_t size() const { return size_; }
    std::uint16_t count() const { return count_; }
    std::uint64_t seq() const { return sys::load_be64(buf_.data() + 10); }

private:
    void write_count() { sys::store_be16(buf_.data() + 18, count_); }
    Session session_;
    std::size_t max_;
    std::array<std::byte, kMaxPacket> buf_{};
    std::size_t size_{kHeader};
    std::uint16_t count_{0};
};

struct Request {
    Session session{};
    std::uint64_t seq{};
    std::uint16_t count{};

    std::size_t encode(std::byte* out) const {
        std::memcpy(out, session.data(), 10);
        sys::store_be64(out + 10, seq);
        sys::store_be16(out + 18, count);
        return kHeader;
    }
    static bool decode(const std::byte* p, std::size_t n, Request& r) {
        if (n != kHeader) return false;
        std::memcpy(r.session.data(), p, 10);
        r.seq = sys::load_be64(p + 10);
        r.count = sys::load_be16(p + 18);
        return true;
    }
};

struct ReceiverStats {
    std::uint64_t packets{}, duplicate_packets{}, delivered{}, buffered_packets{}, gaps{}, requests{}, requested_messages{},
        malformed{}, wrong_session{}, overflow{};
};

struct ReceiverConfig {
    std::uint64_t first_seq = 1;            // 0: start from the first packet seen
    std::uint64_t arbitration_ns = 50'000;  // wait this long for the other line
    std::uint64_t retry_ns = 2'000'000;     // re-request again if still missing
    std::size_t max_pending = 1024;         // early packets held while a gap is open
    std::uint16_t max_request = 1000;       // messages per request packet
};

class Receiver {
public:
    using Config = ReceiverConfig;

    explicit Receiver(Config c = {}) : cfg_(c), expected_(c.first_seq), pending_(c.max_pending) {}

    // Feeds one datagram from any line; delivers in-sequence messages to
    // sink(msg, len, seq). Returns the number of messages delivered.
    template <class Sink>
    std::size_t on_packet(const std::byte* p, std::size_t n, std::uint64_t now_ns, Sink&& sink) {
        PacketView v;
        if (!parse(p, n, v)) {
            ++stats_.malformed;
            return 0;
        }
        ++stats_.packets;
        if (!locked_) {
            session_ = v.session;
            locked_ = true;
            if (expected_ == 0) expected_ = v.seq;
        } else if (v.session != session_) [[unlikely]] {
            ++stats_.wrong_session;
            return 0;
        }
        if (v.end_of_session()) ended_ = true;
        const std::uint64_t end = v.seq + v.messages();  // one past the last message
        if (v.messages() == 0) {  // heartbeat / end of session: seq = sender's next
            note_horizon(v.seq, now_ns);
            return 0;
        }
        if (end <= expected_) {
            ++stats_.duplicate_packets;
            return 0;
        }
        if (v.seq > expected_) {  // early: hold it until the gap fills
            note_horizon(v.seq, now_ns);
            hold(p, n, v.seq, end);
            return 0;
        }
        std::size_t delivered = deliver(v, sink);
        if (delivered == 0 && end > expected_) return 0;  // malformed
        delivered += drain(sink);
        if (expected_ >= horizon_) gap_since_ = 0;
        else if (!gap_since_) gap_since_ = now_ns;
        return delivered;
    }

    // A re-request to send now, if a gap has outlived the arbitration delay.
    bool request_due(std::uint64_t now_ns, Request& r) {
        if (!gap_since_ || expected_ >= horizon_) return false;
        if (now_ns - gap_since_ < cfg_.arbitration_ns) return false;
        if (last_request_ && now_ns - last_request_ < cfg_.retry_ns) return false;
        std::uint64_t hi = horizon_;
        if (pending_count_)
            for (const Pending& q : pending_)
                if (q.used && q.seq < hi) hi = q.seq;
        r.session = session_;
        r.seq = expected_;
        r.count = static_cast<std::uint16_t>(std::min<std::uint64_t>(hi - expected_, cfg_.max_request));
        last_request_ = now_ns;
        ++stats_.requests;
        stats_.requested_messages += r.count;
        return r.count > 0;
    }

    std::uint64_t expected() const { return expected_; }
    bool in_gap() const { return expected_ < horizon_; }
    bool ended() const { return ended_ && !in_gap(); }
    const ReceiverStats& stats() const { return stats_; }
    const Session& session() const { return session_; }

private:
    struct Pending {
        bool used{false};
        std::uint64_t seq{}, end{};
        std::size_t size{};
        std::array<std::byte, kMaxPacket> data{};
    };

    void note_horizon(std::uint64_t seq, std::uint64_t now_ns) {
        if (seq > horizon_) horizon_ = seq;
        if (horizon_ > expected_ && !gap_since_) {
            gap_since_ = now_ns;
            ++stats_.gaps;
        }
    }

    void hold(const std::byte* p, std::size_t n, std::uint64_t seq, std::uint64_t end) {
        if (end > horizon_) horizon_ = end;
        Pending* free = nullptr;
        for (Pending& q : pending_) {
            if (q.used && q.seq == seq) {  // same packet from the other line
                ++stats_.duplicate_packets;
                return;
            }
            if (!q.used && !free) free = &q;
        }
        if (!free || n > kMaxPacket) {
            ++stats_.overflow;  // dropped; it will be re-requested with the gap
            return;
        }
        free->used = true;
        ++pending_count_;
        free->seq = seq;
        free->end = end;
        free->size = n;
        std::memcpy(free->data.data(), p, n);
        ++stats_.buffered_packets;
    }

    template <class Sink>
    std::size_t deliver(const PacketView& v, Sink& sink) {
        std::size_t delivered = 0;
        const bool ok = for_each_message(v, [&](const std::byte* m, std::size_t len, std::uint64_t seq) {
            if (seq < expected_) return;  // already delivered from the other line
            sink(m, len, seq);
            ++delivered;
        });
        if (!ok) {
            ++stats_.malformed;
            return 0;
        }
        expected_ = std::max(expected_, v.seq + v.messages());
        if (expected_ > horizon_) horizon_ = expected_;
        stats_.delivered += delivered;
        return delivered;
    }

    template <class Sink>
    std::size_t drain(Sink& sink) {
        std::size_t delivered = 0;
        for (bool progress = pending_count_ > 0; progress;) {
            progress = false;
            for (Pending& q : pending_) {
                if (!q.used || q.seq > expected_) continue;
                q.used = false;
                --pending_count_;
                if (q.end <= expected_) continue;
                PacketView v;
                parse(q.data.data(), q.size, v);
                delivered += deliver(v, sink);
                progress = true;
            }
        }
        return delivered;
    }

    Config cfg_;
    std::uint64_t expected_, horizon_{0}, gap_since_{0}, last_request_{0};
    Session session_{};
    bool locked_{false}, ended_{false};
    std::vector<Pending> pending_;
    std::size_t pending_count_{0};
    ReceiverStats stats_{};
};

}  // namespace cpeed::mold

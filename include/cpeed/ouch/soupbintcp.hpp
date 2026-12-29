#pragma once
// SoupBinTCP 3.0, NASDAQ's session layer for order entry over TCP (OUCH runs inside it).
// Every logical packet is length(2, big-endian; counts the type byte and payload),
// type(1), payload. The client logs in, sends orders as Unsequenced Data and receives
// the venue's replies as Sequenced Data; both sides send heartbeats after 1 s of silence
// and drop the connection after 15 s without traffic.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include "../sys/endian.hpp"

namespace cpeed::soup {

namespace type {
inline constexpr char Debug = '+';
inline constexpr char LoginAccepted = 'A';
inline constexpr char LoginRejected = 'J';
inline constexpr char SequencedData = 'S';
inline constexpr char ServerHeartbeat = 'H';
inline constexpr char EndOfSession = 'Z';
inline constexpr char LoginRequest = 'L';
inline constexpr char UnsequencedData = 'U';
inline constexpr char ClientHeartbeat = 'R';
inline constexpr char LogoutRequest = 'O';
}  // namespace type

inline constexpr std::uint64_t kHeartbeatNs = 1'000'000'000;
inline constexpr std::uint64_t kTimeoutNs = 15'000'000'000;
inline constexpr std::size_t kMaxPayload = 65534;

inline std::size_t write_packet(std::byte* out, char t, const void* payload = nullptr, std::size_t n = 0) {
    sys::store_be16(out, static_cast<std::uint16_t>(n + 1));
    out[2] = static_cast<std::byte>(t);
    if (n) std::memcpy(out + 3, payload, n);
    return n + 3;
}

namespace detail {
inline void field(std::byte* out, std::string_view v, std::size_t width, bool right_align = false) {
    std::memset(out, ' ', width);
    const std::size_t n = std::min(v.size(), width);
    std::memcpy(out + (right_align ? width - n : 0), v.data(), n);
}
inline std::string_view trimmed(const std::byte* p, std::size_t n) {
    std::string_view s(reinterpret_cast<const char*>(p), n);
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}
}  // namespace detail

// Login Request: username(6) password(10) requested session(10) requested sequence(20,
// ASCII, right-aligned; 0 = start from the current end, 1 = everything).
inline std::size_t login_request(std::byte* out, std::string_view user, std::string_view pass, std::string_view session,
                                 std::uint64_t seq) {
    std::byte p[46];
    detail::field(p, user, 6);
    detail::field(p + 6, pass, 10);
    detail::field(p + 16, session, 10, true);
    detail::field(p + 26, std::to_string(seq), 20, true);
    return write_packet(out, type::LoginRequest, p, sizeof p);
}

struct Login {
    std::string user, pass, session;
    std::uint64_t seq{};
    static bool decode(const std::byte* p, std::size_t n, Login& l) {
        if (n != 46) return false;
        l.user = detail::trimmed(p, 6);
        l.pass = detail::trimmed(p + 6, 10);
        l.session = detail::trimmed(p + 16, 10);
        const std::string_view s = detail::trimmed(p + 26, 20);
        l.seq = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return false;
            l.seq = l.seq * 10 + static_cast<std::uint64_t>(c - '0');
        }
        return true;
    }
};

// Login Accepted: session(10) sequence number of the next Sequenced Data packet(20).
inline std::size_t login_accepted(std::byte* out, std::string_view session, std::uint64_t next_seq) {
    std::byte p[30];
    detail::field(p, session, 10, true);
    detail::field(p + 10, std::to_string(next_seq), 20, true);
    return write_packet(out, type::LoginAccepted, p, sizeof p);
}

// Splits a TCP byte stream into SoupBinTCP packets. Reads go straight into the buffer
// (write_ptr/commit); complete packets are handed out in place.
class Framer {
public:
    explicit Framer(std::size_t capacity = 1u << 16) : buf_(capacity) {}

    std::byte* write_ptr() {
        if (start_ > 0 && (end_ == buf_.size() || start_ == end_)) compact();
        return buf_.data() + end_;
    }
    std::size_t write_space() const { return buf_.size() - end_; }
    void commit(std::size_t n) { end_ += n; }

    // Next complete packet: its type and payload (without length and type).
    bool next(char& t, const std::byte*& payload, std::size_t& n) {
        if (end_ - start_ < 3) return false;
        const std::size_t len = sys::load_be16(buf_.data() + start_);
        if (len == 0) {  // invalid: a packet always has a type byte
            bad_ = true;
            return false;
        }
        if (end_ - start_ < 2 + len) {
            if (2 + len > buf_.size()) bad_ = true;
            return false;
        }
        t = static_cast<char>(buf_[start_ + 2]);
        payload = buf_.data() + start_ + 3;
        n = len - 1;
        start_ += 2 + len;
        return true;
    }
    bool bad() const { return bad_; }
    std::size_t buffered() const { return end_ - start_; }

private:
    void compact() {
        std::memmove(buf_.data(), buf_.data() + start_, end_ - start_);
        end_ -= start_;
        start_ = 0;
    }
    std::vector<std::byte> buf_;
    std::size_t start_{0}, end_{0};
    bool bad_{false};
};

}  // namespace cpeed::soup

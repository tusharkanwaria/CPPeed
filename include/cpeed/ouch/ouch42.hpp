#pragma once
// NASDAQ OUCH 4.2 order entry messages (carried in SoupBinTCP). Inbound: Enter Order,
// Cancel Order. Outbound (each starts with an 8-byte timestamp, ns since midnight):
// System Event, Accepted, Canceled, Executed, Rejected. Integers are big-endian; prices
// have 4 implied decimals; text fields are left-aligned and space padded.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include "../sys/endian.hpp"

namespace cpeed::ouch {

using Token = std::array<char, 14>;
using Stock = std::array<char, 8>;

inline constexpr std::uint32_t kTifIoc = 0;
inline constexpr std::uint32_t kTifDay = 99'998;  // until the end of market hours

template <std::size_t N>
inline std::array<char, N> text(std::string_view s) {
    std::array<char, N> a;
    a.fill(' ');
    std::memcpy(a.data(), s.data(), s.size() < N ? s.size() : N);
    return a;
}

namespace detail {
template <std::size_t N>
inline void put(std::byte* p, const std::array<char, N>& a) { std::memcpy(p, a.data(), N); }
template <std::size_t N>
inline std::array<char, N> get(const std::byte* p) {
    std::array<char, N> a;
    std::memcpy(a.data(), p, N);
    return a;
}
inline char ch(const std::byte* p) { return static_cast<char>(*p); }
}  // namespace detail

struct EnterOrder {
    static constexpr char kType = 'O';
    static constexpr std::size_t kLength = 49;
    Token token{};
    char side{'B'};  // B buy, S sell, T sell short, E sell short exempt
    std::uint32_t shares{};
    Stock stock{};
    std::uint32_t price{};
    std::uint32_t tif{kTifIoc};
    std::array<char, 4> firm{' ', ' ', ' ', ' '};
    char display{'Y'}, capacity{'P'}, iso{'N'};
    std::uint32_t min_qty{};
    char cross_type{'N'}, customer_type{' '};

    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        detail::put(p + 1, token);
        p[15] = static_cast<std::byte>(side);
        sys::store_be32(p + 16, shares);
        detail::put(p + 20, stock);
        sys::store_be32(p + 28, price);
        sys::store_be32(p + 32, tif);
        detail::put(p + 36, firm);
        p[40] = static_cast<std::byte>(display);
        p[41] = static_cast<std::byte>(capacity);
        p[42] = static_cast<std::byte>(iso);
        sys::store_be32(p + 43, min_qty);
        p[47] = static_cast<std::byte>(cross_type);
        p[48] = static_cast<std::byte>(customer_type);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, EnterOrder& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.token = detail::get<14>(p + 1);
        m.side = detail::ch(p + 15);
        m.shares = sys::load_be32(p + 16);
        m.stock = detail::get<8>(p + 20);
        m.price = sys::load_be32(p + 28);
        m.tif = sys::load_be32(p + 32);
        m.firm = detail::get<4>(p + 36);
        m.display = detail::ch(p + 40);
        m.capacity = detail::ch(p + 41);
        m.iso = detail::ch(p + 42);
        m.min_qty = sys::load_be32(p + 43);
        m.cross_type = detail::ch(p + 47);
        m.customer_type = detail::ch(p + 48);
        return true;
    }
};

// A pre-built Enter Order inside its SoupBinTCP frame (52 bytes): everything that does
// not change between orders (stock, side, time in force, firm, flags) is written once;
// sending an order then patches the token, shares and price, three stores into a buffer
// that is already the exact bytes to put on the socket.
class EnterOrderTemplate {
public:
    static constexpr std::size_t kSize = 3 + EnterOrder::kLength;

    explicit EnterOrderTemplate(const EnterOrder& base) {
        sys::store_be16(buf_.data(), static_cast<std::uint16_t>(EnterOrder::kLength + 1));
        buf_[2] = static_cast<std::byte>('U');  // SoupBinTCP Unsequenced Data
        base.encode(buf_.data() + 3);
    }

    // Token "T" + 13 digits of `n` (zero padded), then shares and price.
    const std::byte* fill(std::uint64_t n, std::uint32_t shares, std::uint32_t price) {
        std::byte* t = buf_.data() + 3 + 1;
        t[0] = static_cast<std::byte>('T');
        for (int i = 13; i >= 1; --i) {
            t[i] = static_cast<std::byte>('0' + n % 10);
            n /= 10;
        }
        sys::store_be32(buf_.data() + 3 + 16, shares);
        sys::store_be32(buf_.data() + 3 + 28, price);
        return buf_.data();
    }
    const std::byte* data() const { return buf_.data(); }

private:
    std::array<std::byte, kSize> buf_{};
};

struct CancelOrder {
    static constexpr char kType = 'X';
    static constexpr std::size_t kLength = 19;
    Token token{};
    std::uint32_t shares{};  // shares to leave open (0 = cancel all)
    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        detail::put(p + 1, token);
        sys::store_be32(p + 15, shares);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, CancelOrder& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.token = detail::get<14>(p + 1);
        m.shares = sys::load_be32(p + 15);
        return true;
    }
};

struct SystemEvent {
    static constexpr char kType = 'S';
    static constexpr std::size_t kLength = 10;
    std::uint64_t timestamp{};
    char event{'S'};  // S start of day, E end of day
    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        sys::store_be64(p + 1, timestamp);
        p[9] = static_cast<std::byte>(event);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, SystemEvent& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.timestamp = sys::load_be64(p + 1);
        m.event = detail::ch(p + 9);
        return true;
    }
};

struct Accepted {
    static constexpr char kType = 'A';
    static constexpr std::size_t kLength = 66;
    std::uint64_t timestamp{};
    Token token{};
    char side{};
    std::uint32_t shares{};
    Stock stock{};
    std::uint32_t price{}, tif{};
    std::array<char, 4> firm{};
    char display{};
    std::uint64_t order_ref{};
    char capacity{}, iso{};
    std::uint32_t min_qty{};
    char cross_type{}, state{'L'}, bbo_weight{' '};

    static Accepted from(const EnterOrder& o, std::uint64_t ts, std::uint64_t ref) {
        Accepted a;
        a.timestamp = ts;
        a.token = o.token;
        a.side = o.side;
        a.shares = o.shares;
        a.stock = o.stock;
        a.price = o.price;
        a.tif = o.tif;
        a.firm = o.firm;
        a.display = o.display;
        a.order_ref = ref;
        a.capacity = o.capacity;
        a.iso = o.iso;
        a.min_qty = o.min_qty;
        a.cross_type = o.cross_type;
        return a;
    }
    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        sys::store_be64(p + 1, timestamp);
        detail::put(p + 9, token);
        p[23] = static_cast<std::byte>(side);
        sys::store_be32(p + 24, shares);
        detail::put(p + 28, stock);
        sys::store_be32(p + 36, price);
        sys::store_be32(p + 40, tif);
        detail::put(p + 44, firm);
        p[48] = static_cast<std::byte>(display);
        sys::store_be64(p + 49, order_ref);
        p[57] = static_cast<std::byte>(capacity);
        p[58] = static_cast<std::byte>(iso);
        sys::store_be32(p + 59, min_qty);
        p[63] = static_cast<std::byte>(cross_type);
        p[64] = static_cast<std::byte>(state);
        p[65] = static_cast<std::byte>(bbo_weight);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, Accepted& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.timestamp = sys::load_be64(p + 1);
        m.token = detail::get<14>(p + 9);
        m.side = detail::ch(p + 23);
        m.shares = sys::load_be32(p + 24);
        m.stock = detail::get<8>(p + 28);
        m.price = sys::load_be32(p + 36);
        m.tif = sys::load_be32(p + 40);
        m.firm = detail::get<4>(p + 44);
        m.display = detail::ch(p + 48);
        m.order_ref = sys::load_be64(p + 49);
        m.capacity = detail::ch(p + 57);
        m.iso = detail::ch(p + 58);
        m.min_qty = sys::load_be32(p + 59);
        m.cross_type = detail::ch(p + 63);
        m.state = detail::ch(p + 64);
        m.bbo_weight = detail::ch(p + 65);
        return true;
    }
};

struct Canceled {
    static constexpr char kType = 'C';
    static constexpr std::size_t kLength = 28;
    std::uint64_t timestamp{};
    Token token{};
    std::uint32_t decrement{};
    char reason{'I'};  // I immediate or cancel, U user requested, ...
    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        sys::store_be64(p + 1, timestamp);
        detail::put(p + 9, token);
        sys::store_be32(p + 23, decrement);
        p[27] = static_cast<std::byte>(reason);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, Canceled& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.timestamp = sys::load_be64(p + 1);
        m.token = detail::get<14>(p + 9);
        m.decrement = sys::load_be32(p + 23);
        m.reason = detail::ch(p + 27);
        return true;
    }
};

struct Executed {
    static constexpr char kType = 'E';
    static constexpr std::size_t kLength = 40;
    std::uint64_t timestamp{};
    Token token{};
    std::uint32_t shares{}, price{};
    char liquidity{'R'};  // A added, R removed
    std::uint64_t match{};
    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        sys::store_be64(p + 1, timestamp);
        detail::put(p + 9, token);
        sys::store_be32(p + 23, shares);
        sys::store_be32(p + 27, price);
        p[31] = static_cast<std::byte>(liquidity);
        sys::store_be64(p + 32, match);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, Executed& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.timestamp = sys::load_be64(p + 1);
        m.token = detail::get<14>(p + 9);
        m.shares = sys::load_be32(p + 23);
        m.price = sys::load_be32(p + 27);
        m.liquidity = detail::ch(p + 31);
        m.match = sys::load_be64(p + 32);
        return true;
    }
};

struct Rejected {
    static constexpr char kType = 'J';
    static constexpr std::size_t kLength = 24;
    std::uint64_t timestamp{};
    Token token{};
    char reason{'O'};  // O other, S invalid stock, Z quantity exceeds limit, ...
    std::size_t encode(std::byte* p) const {
        p[0] = static_cast<std::byte>(kType);
        sys::store_be64(p + 1, timestamp);
        detail::put(p + 9, token);
        p[23] = static_cast<std::byte>(reason);
        return kLength;
    }
    static bool decode(const std::byte* p, std::size_t n, Rejected& m) {
        if (n < kLength || detail::ch(p) != kType) return false;
        m.timestamp = sys::load_be64(p + 1);
        m.token = detail::get<14>(p + 9);
        m.reason = detail::ch(p + 23);
        return true;
    }
};

}  // namespace cpeed::ouch

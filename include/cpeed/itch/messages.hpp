#pragma once
// NASDAQ TotalView-ITCH 5.0 messages: decoded views (host byte order) and encoders.
// Layouts follow the NASDAQ TotalView-ITCH 5.0 specification. Every message starts
// with the same 11-byte header: type(1) stock locate(2) tracking number(2) timestamp(6,
// nanoseconds since midnight). Prices are 4-byte integers with 4 implied decimals.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include "../sys/endian.hpp"

namespace cpeed::itch {

using Symbol = std::array<char, 8>;  // left-justified, space padded
inline constexpr std::size_t kMaxMessage = 50;

inline Symbol make_symbol(std::string_view s) {
    Symbol out;
    out.fill(' ');
    std::memcpy(out.data(), s.data(), s.size() < 8 ? s.size() : 8);
    return out;
}
inline std::string_view trim(const Symbol& s) {
    std::size_t n = 8;
    while (n > 0 && s[n - 1] == ' ') --n;
    return {s.data(), n};
}

namespace detail {
struct In {
    const std::byte* p;
    char c(std::size_t o) const { return static_cast<char>(p[o]); }
    std::uint16_t u16(std::size_t o) const { return sys::load_be16(p + o); }
    std::uint32_t u32(std::size_t o) const { return sys::load_be32(p + o); }
    std::uint64_t u48(std::size_t o) const { return sys::load_be48(p + o); }
    std::uint64_t u64(std::size_t o) const { return sys::load_be64(p + o); }
    template <std::size_t N>
    std::array<char, N> a(std::size_t o) const {
        std::array<char, N> r;
        std::memcpy(r.data(), p + o, N);
        return r;
    }
};
struct Out {
    std::byte* p;
    void c(std::size_t o, char v) const { p[o] = static_cast<std::byte>(v); }
    void u16(std::size_t o, std::uint16_t v) const { sys::store_be16(p + o, v); }
    void u32(std::size_t o, std::uint32_t v) const { sys::store_be32(p + o, v); }
    void u48(std::size_t o, std::uint64_t v) const { sys::store_be48(p + o, v); }
    void u64(std::size_t o, std::uint64_t v) const { sys::store_be64(p + o, v); }
    template <std::size_t N>
    void a(std::size_t o, const std::array<char, N>& v) const { std::memcpy(p + o, v.data(), N); }
};
}  // namespace detail

struct Header {
    std::uint16_t locate{};
    std::uint16_t tracking{};
    std::uint64_t timestamp{};  // ns since midnight

    void read(detail::In in) {
        locate = in.u16(1);
        tracking = in.u16(3);
        timestamp = in.u48(5);
    }
    void write(detail::Out out, char type) const {
        out.c(0, type);
        out.u16(1, locate);
        out.u16(3, tracking);
        out.u48(5, timestamp);
    }
};

#define CPEED_ITCH_MESSAGE(Name, Type, Length)                     \
    static constexpr char kType = Type;                            \
    static constexpr std::size_t kLength = Length;                 \
    static Name decode(const std::byte* p) {                       \
        Name m;                                                    \
        m.read(detail::In{p});                                     \
        return m;                                                  \
    }                                                              \
    std::size_t encode(std::byte* p) const {                       \
        write(detail::Out{p});                                     \
        return kLength;                                            \
    }

struct SystemEvent : Header {
    CPEED_ITCH_MESSAGE(SystemEvent, 'S', 12)
    char event{};  // O start of messages, S start of system hours, Q start of market hours,
                   // M end of market hours, E end of system hours, C end of messages
    void read(detail::In in) { Header::read(in); event = in.c(11); }
    void write(detail::Out o) const { Header::write(o, kType); o.c(11, event); }
};

struct StockDirectory : Header {
    CPEED_ITCH_MESSAGE(StockDirectory, 'R', 39)
    Symbol stock{};
    char market_category{}, financial_status{};
    std::uint32_t round_lot_size{};
    char round_lots_only{}, issue_classification{};
    std::array<char, 2> issue_subtype{};
    char authenticity{}, short_sale_threshold{}, ipo_flag{}, luld_tier{}, etp_flag{};
    std::uint32_t etp_leverage{};
    char inverse{};
    void read(detail::In in) {
        Header::read(in);
        stock = in.a<8>(11);
        market_category = in.c(19);
        financial_status = in.c(20);
        round_lot_size = in.u32(21);
        round_lots_only = in.c(25);
        issue_classification = in.c(26);
        issue_subtype = in.a<2>(27);
        authenticity = in.c(29);
        short_sale_threshold = in.c(30);
        ipo_flag = in.c(31);
        luld_tier = in.c(32);
        etp_flag = in.c(33);
        etp_leverage = in.u32(34);
        inverse = in.c(38);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.a(11, stock);
        o.c(19, market_category);
        o.c(20, financial_status);
        o.u32(21, round_lot_size);
        o.c(25, round_lots_only);
        o.c(26, issue_classification);
        o.a(27, issue_subtype);
        o.c(29, authenticity);
        o.c(30, short_sale_threshold);
        o.c(31, ipo_flag);
        o.c(32, luld_tier);
        o.c(33, etp_flag);
        o.u32(34, etp_leverage);
        o.c(38, inverse);
    }
};

struct StockTradingAction : Header {
    CPEED_ITCH_MESSAGE(StockTradingAction, 'H', 25)
    Symbol stock{};
    char state{}, reserved{};  // H halted, P paused, Q quotation only, T trading
    std::array<char, 4> reason{};
    void read(detail::In in) { Header::read(in); stock = in.a<8>(11); state = in.c(19); reserved = in.c(20); reason = in.a<4>(21); }
    void write(detail::Out o) const { Header::write(o, kType); o.a(11, stock); o.c(19, state); o.c(20, reserved); o.a(21, reason); }
};

struct RegShoRestriction : Header {
    CPEED_ITCH_MESSAGE(RegShoRestriction, 'Y', 20)
    Symbol stock{};
    char action{};
    void read(detail::In in) { Header::read(in); stock = in.a<8>(11); action = in.c(19); }
    void write(detail::Out o) const { Header::write(o, kType); o.a(11, stock); o.c(19, action); }
};

struct MarketParticipantPosition : Header {
    CPEED_ITCH_MESSAGE(MarketParticipantPosition, 'L', 26)
    std::array<char, 4> mpid{};
    Symbol stock{};
    char primary{}, mode{}, state{};
    void read(detail::In in) {
        Header::read(in);
        mpid = in.a<4>(11);
        stock = in.a<8>(15);
        primary = in.c(23);
        mode = in.c(24);
        state = in.c(25);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.a(11, mpid);
        o.a(15, stock);
        o.c(23, primary);
        o.c(24, mode);
        o.c(25, state);
    }
};

struct MwcbDeclineLevel : Header {
    CPEED_ITCH_MESSAGE(MwcbDeclineLevel, 'V', 35)
    std::uint64_t level1{}, level2{}, level3{};  // 8 implied decimals
    void read(detail::In in) { Header::read(in); level1 = in.u64(11); level2 = in.u64(19); level3 = in.u64(27); }
    void write(detail::Out o) const { Header::write(o, kType); o.u64(11, level1); o.u64(19, level2); o.u64(27, level3); }
};

struct MwcbStatus : Header {
    CPEED_ITCH_MESSAGE(MwcbStatus, 'W', 12)
    char breached_level{};
    void read(detail::In in) { Header::read(in); breached_level = in.c(11); }
    void write(detail::Out o) const { Header::write(o, kType); o.c(11, breached_level); }
};

struct IpoQuotingPeriod : Header {
    CPEED_ITCH_MESSAGE(IpoQuotingPeriod, 'K', 28)
    Symbol stock{};
    std::uint32_t release_time{};
    char qualifier{};
    std::uint32_t price{};
    void read(detail::In in) { Header::read(in); stock = in.a<8>(11); release_time = in.u32(19); qualifier = in.c(23); price = in.u32(24); }
    void write(detail::Out o) const { Header::write(o, kType); o.a(11, stock); o.u32(19, release_time); o.c(23, qualifier); o.u32(24, price); }
};

struct LuldAuctionCollar : Header {
    CPEED_ITCH_MESSAGE(LuldAuctionCollar, 'J', 35)
    Symbol stock{};
    std::uint32_t reference_price{}, upper_price{}, lower_price{}, extension{};
    void read(detail::In in) {
        Header::read(in);
        stock = in.a<8>(11);
        reference_price = in.u32(19);
        upper_price = in.u32(23);
        lower_price = in.u32(27);
        extension = in.u32(31);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.a(11, stock);
        o.u32(19, reference_price);
        o.u32(23, upper_price);
        o.u32(27, lower_price);
        o.u32(31, extension);
    }
};

struct OperationalHalt : Header {
    CPEED_ITCH_MESSAGE(OperationalHalt, 'h', 21)
    Symbol stock{};
    char market_code{}, action{};
    void read(detail::In in) { Header::read(in); stock = in.a<8>(11); market_code = in.c(19); action = in.c(20); }
    void write(detail::Out o) const { Header::write(o, kType); o.a(11, stock); o.c(19, market_code); o.c(20, action); }
};

// 'A' (no attribution) and 'F' (with MPID) decode to the same struct.
struct AddOrder : Header {
    static constexpr char kType = 'A', kTypeAttributed = 'F';
    static constexpr std::size_t kLength = 36, kLengthAttributed = 40;
    std::uint64_t ref{};
    char side{};  // B or S
    std::uint32_t shares{};
    Symbol stock{};
    std::uint32_t price{};
    std::array<char, 4> mpid{};
    bool attributed{false};

    static AddOrder decode(const std::byte* p) {
        AddOrder m;
        const detail::In in{p};
        m.Header::read(in);
        m.ref = in.u64(11);
        m.side = in.c(19);
        m.shares = in.u32(20);
        m.stock = in.a<8>(24);
        m.price = in.u32(32);
        m.attributed = in.c(0) == kTypeAttributed;
        if (m.attributed) m.mpid = in.a<4>(36);
        return m;
    }
    std::size_t encode(std::byte* p) const {
        const detail::Out o{p};
        Header::write(o, attributed ? kTypeAttributed : kType);
        o.u64(11, ref);
        o.c(19, side);
        o.u32(20, shares);
        o.a(24, stock);
        o.u32(32, price);
        if (!attributed) return kLength;
        o.a(36, mpid);
        return kLengthAttributed;
    }
};

struct OrderExecuted : Header {
    CPEED_ITCH_MESSAGE(OrderExecuted, 'E', 31)
    std::uint64_t ref{};
    std::uint32_t shares{};
    std::uint64_t match{};
    void read(detail::In in) { Header::read(in); ref = in.u64(11); shares = in.u32(19); match = in.u64(23); }
    void write(detail::Out o) const { Header::write(o, kType); o.u64(11, ref); o.u32(19, shares); o.u64(23, match); }
};

struct OrderExecutedWithPrice : Header {
    CPEED_ITCH_MESSAGE(OrderExecutedWithPrice, 'C', 36)
    std::uint64_t ref{};
    std::uint32_t shares{};
    std::uint64_t match{};
    char printable{};  // N: not for volume (the cross print covers it)
    std::uint32_t price{};
    void read(detail::In in) {
        Header::read(in);
        ref = in.u64(11);
        shares = in.u32(19);
        match = in.u64(23);
        printable = in.c(31);
        price = in.u32(32);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.u64(11, ref);
        o.u32(19, shares);
        o.u64(23, match);
        o.c(31, printable);
        o.u32(32, price);
    }
};

struct OrderCancel : Header {
    CPEED_ITCH_MESSAGE(OrderCancel, 'X', 23)
    std::uint64_t ref{};
    std::uint32_t shares{};  // cancelled (removed) shares
    void read(detail::In in) { Header::read(in); ref = in.u64(11); shares = in.u32(19); }
    void write(detail::Out o) const { Header::write(o, kType); o.u64(11, ref); o.u32(19, shares); }
};

struct OrderDelete : Header {
    CPEED_ITCH_MESSAGE(OrderDelete, 'D', 19)
    std::uint64_t ref{};
    void read(detail::In in) { Header::read(in); ref = in.u64(11); }
    void write(detail::Out o) const { Header::write(o, kType); o.u64(11, ref); }
};

struct OrderReplace : Header {
    CPEED_ITCH_MESSAGE(OrderReplace, 'U', 35)
    std::uint64_t old_ref{}, new_ref{};
    std::uint32_t shares{}, price{};
    void read(detail::In in) { Header::read(in); old_ref = in.u64(11); new_ref = in.u64(19); shares = in.u32(27); price = in.u32(31); }
    void write(detail::Out o) const { Header::write(o, kType); o.u64(11, old_ref); o.u64(19, new_ref); o.u32(27, shares); o.u32(31, price); }
};

// Execution against a non-displayed order: no book change.
struct Trade : Header {
    CPEED_ITCH_MESSAGE(Trade, 'P', 44)
    std::uint64_t ref{};
    char side{};
    std::uint32_t shares{};
    Symbol stock{};
    std::uint32_t price{};
    std::uint64_t match{};
    void read(detail::In in) {
        Header::read(in);
        ref = in.u64(11);
        side = in.c(19);
        shares = in.u32(20);
        stock = in.a<8>(24);
        price = in.u32(32);
        match = in.u64(36);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.u64(11, ref);
        o.c(19, side);
        o.u32(20, shares);
        o.a(24, stock);
        o.u32(32, price);
        o.u64(36, match);
    }
};

struct CrossTrade : Header {
    CPEED_ITCH_MESSAGE(CrossTrade, 'Q', 40)
    std::uint64_t shares{};
    Symbol stock{};
    std::uint32_t price{};
    std::uint64_t match{};
    char cross_type{};  // O opening, C closing, H halt/IPO, I intraday
    void read(detail::In in) {
        Header::read(in);
        shares = in.u64(11);
        stock = in.a<8>(19);
        price = in.u32(27);
        match = in.u64(31);
        cross_type = in.c(39);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.u64(11, shares);
        o.a(19, stock);
        o.u32(27, price);
        o.u64(31, match);
        o.c(39, cross_type);
    }
};

struct BrokenTrade : Header {
    CPEED_ITCH_MESSAGE(BrokenTrade, 'B', 19)
    std::uint64_t match{};
    void read(detail::In in) { Header::read(in); match = in.u64(11); }
    void write(detail::Out o) const { Header::write(o, kType); o.u64(11, match); }
};

struct Noii : Header {
    CPEED_ITCH_MESSAGE(Noii, 'I', 50)
    std::uint64_t paired{}, imbalance{};
    char direction{};
    Symbol stock{};
    std::uint32_t far_price{}, near_price{}, reference_price{};
    char cross_type{}, price_variation{};
    void read(detail::In in) {
        Header::read(in);
        paired = in.u64(11);
        imbalance = in.u64(19);
        direction = in.c(27);
        stock = in.a<8>(28);
        far_price = in.u32(36);
        near_price = in.u32(40);
        reference_price = in.u32(44);
        cross_type = in.c(48);
        price_variation = in.c(49);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.u64(11, paired);
        o.u64(19, imbalance);
        o.c(27, direction);
        o.a(28, stock);
        o.u32(36, far_price);
        o.u32(40, near_price);
        o.u32(44, reference_price);
        o.c(48, cross_type);
        o.c(49, price_variation);
    }
};

struct Rpii : Header {
    CPEED_ITCH_MESSAGE(Rpii, 'N', 20)
    Symbol stock{};
    char interest{};
    void read(detail::In in) { Header::read(in); stock = in.a<8>(11); interest = in.c(19); }
    void write(detail::Out o) const { Header::write(o, kType); o.a(11, stock); o.c(19, interest); }
};

struct DirectListingPriceDiscovery : Header {
    CPEED_ITCH_MESSAGE(DirectListingPriceDiscovery, 'O', 48)
    Symbol stock{};
    char open_eligible{};
    std::uint32_t min_price{}, max_price{}, near_price{};
    std::uint64_t near_time{};
    std::uint32_t lower_collar{}, upper_collar{};
    void read(detail::In in) {
        Header::read(in);
        stock = in.a<8>(11);
        open_eligible = in.c(19);
        min_price = in.u32(20);
        max_price = in.u32(24);
        near_price = in.u32(28);
        near_time = in.u64(32);
        lower_collar = in.u32(40);
        upper_collar = in.u32(44);
    }
    void write(detail::Out o) const {
        Header::write(o, kType);
        o.a(11, stock);
        o.c(19, open_eligible);
        o.u32(20, min_price);
        o.u32(24, max_price);
        o.u32(28, near_price);
        o.u64(32, near_time);
        o.u32(40, lower_collar);
        o.u32(44, upper_collar);
    }
};

#undef CPEED_ITCH_MESSAGE

// Expected length per message type; 0 = unknown type.
inline constexpr std::array<std::uint8_t, 256> kLengths = [] {
    std::array<std::uint8_t, 256> t{};
    t['S'] = 12; t['R'] = 39; t['H'] = 25; t['Y'] = 20; t['L'] = 26; t['V'] = 35; t['W'] = 12;
    t['K'] = 28; t['J'] = 35; t['h'] = 21; t['A'] = 36; t['F'] = 40; t['E'] = 31; t['C'] = 36;
    t['X'] = 23; t['D'] = 19; t['U'] = 35; t['P'] = 44; t['Q'] = 40; t['B'] = 19; t['I'] = 50;
    t['N'] = 20; t['O'] = 48;
    return t;
}();

}  // namespace cpeed::itch

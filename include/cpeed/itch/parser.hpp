#pragma once
// ITCH 5.0 dispatch. The handler declares `on(const M&)` for the messages it cares about;
// the rest compile to nothing (decoding a message nobody reads is dead code). There is
// no virtual call and no copy of the payload: fields are loaded straight from the buffer.
//
// Framing: NASDAQ's historical files ("BinaryFILE") prefix each message with a 2-byte
// big-endian length; MoldUDP64 packets carry the same 2-byte length per message block.
#include <cstddef>
#include <cstdint>
#include "messages.hpp"

namespace cpeed::itch {

enum class Result : std::uint8_t { Ok, Unknown, Truncated };

namespace detail {
template <class H, class M>
inline void deliver(H& h, const M& m) {
    if constexpr (requires { h.on(m); }) h.on(m);
}
template <class M, class H>
inline Result decode_as(const std::byte* p, std::size_t len, H& h) {
    if (len < M::kLength) [[unlikely]]
        return Result::Truncated;
    deliver(h, M::decode(p));
    return Result::Ok;
}
}  // namespace detail

// One message (without its length prefix). Messages longer than the specification are
// accepted (fields may be appended in future versions); shorter ones are rejected.
template <class H>
inline Result dispatch(const std::byte* p, std::size_t len, H& h) {
    if (len == 0) [[unlikely]]
        return Result::Truncated;
    switch (static_cast<char>(p[0])) {
        case 'A':
            return detail::decode_as<AddOrder>(p, len, h);
        case 'F':
            if (len < AddOrder::kLengthAttributed) [[unlikely]]
                return Result::Truncated;
            detail::deliver(h, AddOrder::decode(p));
            return Result::Ok;
        case 'D': return detail::decode_as<OrderDelete>(p, len, h);
        case 'U': return detail::decode_as<OrderReplace>(p, len, h);
        case 'E': return detail::decode_as<OrderExecuted>(p, len, h);
        case 'X': return detail::decode_as<OrderCancel>(p, len, h);
        case 'C': return detail::decode_as<OrderExecutedWithPrice>(p, len, h);
        case 'P': return detail::decode_as<Trade>(p, len, h);
        case 'Q': return detail::decode_as<CrossTrade>(p, len, h);
        case 'B': return detail::decode_as<BrokenTrade>(p, len, h);
        case 'I': return detail::decode_as<Noii>(p, len, h);
        case 'N': return detail::decode_as<Rpii>(p, len, h);
        case 'S': return detail::decode_as<SystemEvent>(p, len, h);
        case 'R': return detail::decode_as<StockDirectory>(p, len, h);
        case 'H': return detail::decode_as<StockTradingAction>(p, len, h);
        case 'Y': return detail::decode_as<RegShoRestriction>(p, len, h);
        case 'L': return detail::decode_as<MarketParticipantPosition>(p, len, h);
        case 'V': return detail::decode_as<MwcbDeclineLevel>(p, len, h);
        case 'W': return detail::decode_as<MwcbStatus>(p, len, h);
        case 'K': return detail::decode_as<IpoQuotingPeriod>(p, len, h);
        case 'J': return detail::decode_as<LuldAuctionCollar>(p, len, h);
        case 'h': return detail::decode_as<OperationalHalt>(p, len, h);
        case 'O': return detail::decode_as<DirectListingPriceDiscovery>(p, len, h);
        default: return Result::Unknown;
    }
}

// Walks a buffer of length-prefixed messages. A message cut off at the end of the buffer
// is left for the next call (`consumed()` tells the caller how much to keep).
class FrameCursor {
public:
    FrameCursor(const std::byte* p, std::size_t n) : p_(p), n_(n) {}

    // Next complete message, or false when the rest of the buffer is a partial frame.
    bool next(const std::byte*& msg, std::size_t& len) {
        if (n_ - pos_ < 2) return false;
        const std::size_t l = sys::load_be16(p_ + pos_);
        if (n_ - pos_ - 2 < l) return false;
        msg = p_ + pos_ + 2;
        len = l;
        pos_ += 2 + l;
        return true;
    }
    // Start of the message after the current one, if it is already in the buffer (for
    // prefetching its order-table slot while the current message is processed).
    const std::byte* peek(std::size_t& len) const {
        if (n_ - pos_ < 3) return nullptr;
        len = sys::load_be16(p_ + pos_);
        return n_ - pos_ - 2 >= len ? p_ + pos_ + 2 : nullptr;
    }
    std::size_t consumed() const { return pos_; }

private:
    const std::byte* p_;
    std::size_t n_, pos_{0};
};

// Appends one length-prefixed message (BinaryFILE framing) to `out`; returns bytes written.
template <class M>
inline std::size_t write_framed(const M& m, std::byte* out) {
    const std::size_t len = m.encode(out + 2);
    sys::store_be16(out, static_cast<std::uint16_t>(len));
    return len + 2;
}

}  // namespace cpeed::itch

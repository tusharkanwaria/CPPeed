#pragma once
// Shared-memory market data published by the feed handler for other processes
// (strategies, risk, monitoring): a broadcast ring of book updates (every event, in
// order) plus a seqlock-protected top-of-book table indexed by stock locate (latest
// state, readable at any time without following the stream).
#include <cstdint>
#include "broadcast_ring.hpp"
#include "seqlock.hpp"

namespace cpeed::ipc {

struct TopOfBook {
    std::uint64_t exchange_ts{};  // ITCH timestamp, ns since midnight
    std::uint32_t bid_price{}, ask_price{};
    std::uint64_t bid_shares{}, ask_shares{};
};

struct BookUpdate {
    std::uint64_t publish_tsc{};  // producer's TSC when published (same clock on one host)
    std::uint64_t seq{};          // feed sequence number of the ITCH message
    std::uint16_t locate{};
    char kind{};                  // 'T' top of book changed, 'X' execution
    char side{};
    std::uint32_t price{};
    std::uint64_t shares{};
    TopOfBook top{};
};

struct MarketShm {
    static constexpr std::size_t kLocates = 65536;
    BroadcastRing<BookUpdate, 1u << 16> updates;
    Seqlock<TopOfBook> tops[kLocates];
};

}  // namespace cpeed::ipc

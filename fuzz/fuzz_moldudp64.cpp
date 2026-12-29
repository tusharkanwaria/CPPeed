// MoldUDP64 arbitration on arbitrary datagrams: input = [len(2)][datagram]... Messages
// must come out in strictly consecutive sequence order, each at most once.
#include <cstdint>
#include <cstdlib>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/mold/moldudp64.hpp"

using namespace cpeed;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    mold::Receiver::Config cfg;
    cfg.max_pending = 8;
    mold::Receiver rx(cfg);
    const auto* p = reinterpret_cast<const std::byte*>(data);
    std::uint64_t next = 1, now = 0;
    struct Count {
        std::uint64_t n = 0;
        void on(const itch::AddOrder&) { ++n; }
    } h;
    std::size_t off = 0;
    while (size - off >= 2) {
        const std::size_t len = std::min<std::size_t>(sys::load_be16(p + off), size - off - 2);
        rx.on_packet(p + off + 2, len, now += 1000, [&](const std::byte* m, std::size_t l, std::uint64_t seq) {
            if (seq != next) std::abort();
            ++next;
            itch::dispatch(m, l, h);
        });
        mold::Request r;
        rx.request_due(now, r);
        off += 2 + len;
    }
    if (rx.expected() != next) std::abort();
    return 0;
}

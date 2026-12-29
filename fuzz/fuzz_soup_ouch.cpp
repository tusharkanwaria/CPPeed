// SoupBinTCP framing and OUCH 4.2 / login decoding on an arbitrary byte stream, fed in
// pieces of varying size the way recv() returns them.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include "cpeed/ouch/ouch42.hpp"
#include "cpeed/ouch/soupbintcp.hpp"

using namespace cpeed;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    soup::Framer f(512);
    std::size_t off = 0, step = size ? 1 + data[0] % 61 : 1;
    while (off < size && !f.bad()) {
        const std::size_t k = std::min({step, size - off, f.write_space()});
        if (k == 0) break;
        std::memcpy(f.write_ptr(), data + off, k);
        f.commit(k);
        off += k;
        step = step * 7 % 97 + 1;
        char t;
        const std::byte* p;
        std::size_t n;
        while (f.next(t, p, n)) {
            soup::Login l;
            soup::Login::decode(p, n, l);
            ouch::EnterOrder e;
            ouch::CancelOrder c;
            ouch::Accepted a;
            ouch::Executed x;
            ouch::Canceled cc;
            ouch::Rejected j;
            ouch::SystemEvent s;
            if (ouch::EnterOrder::decode(p, n, e)) {
                std::byte buf[64];
                if (e.encode(buf) != 49 || std::memcmp(buf, p, 49) != 0) __builtin_trap();  // lossless round trip
            }
            ouch::CancelOrder::decode(p, n, c);
            ouch::Accepted::decode(p, n, a);
            ouch::Executed::decode(p, n, x);
            ouch::Canceled::decode(p, n, cc);
            ouch::Rejected::decode(p, n, j);
            ouch::SystemEvent::decode(p, n, s);
        }
    }
    return 0;
}

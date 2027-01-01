// cpeed_vwap: hourly and running VWAP per symbol from an ITCH 5.0 feed, as CSV.
//
//   cpeed_vwap FILE|- OUT.csv [--no-cross] [--orders N]
//
// FILE is a NASDAQ BinaryFILE, raw or .gz (needs zlib), or - for stdin. The feed runs
// through the full-market books (executions against displayed orders take their price
// from the book) with itch::HourlyVwap listening: prints as NASDAQ defines them (E; C when
// printable; P; Q unless --no-cross), broken trades (B) taken back out of their hour. One
// row per symbol and hour with prints: symbol,hour,prints,volume,vwap,day_volume,day_vwap.
//
// A program of its own, not a cpeed_itch option: a second MarketBooks instantiation in
// cpeed_itch changed GCC's inlining of the default one (see itch/book.hpp).
#include <fcntl.h>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/itch/vwap.hpp"
#ifdef CPEED_HAVE_ZLIB
#include <zlib.h>
#endif

using namespace cpeed;
using namespace cpeed::itch;

namespace {

[[noreturn]] void usage() {
    std::fputs("usage: cpeed_vwap FILE|- OUT.csv [--no-cross] [--orders N]\n"
               "  FILE          NASDAQ ITCH 5.0 BinaryFILE (raw or .gz); - = stdin\n"
               "  OUT.csv       symbol,hour,prints,volume,vwap,day_volume,day_vwap\n"
               "  --no-cross    leave the crosses (Q: opening, closing, halt, IPO) out\n"
               "  --orders N    order table slots (default 16777216)\n",
               stderr);
    std::exit(2);
}

std::string commas(std::uint64_t v) {
    std::string s = std::to_string(v);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    std::string in, out;
    bool crosses = true;
    std::size_t orders = OrderKey::kDefaultSlots;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--no-cross") crosses = false;
        else if (a == "--orders" && i + 1 < argc) orders = std::stoull(argv[++i]);
        else if (a == "-h" || a == "--help") usage();
        else if (in.empty() && (a == "-" || a[0] != '-')) in = a;
        else if (out.empty() && a[0] != '-') out = a;
        else usage();
    }
    if (in.empty() || out.empty()) usage();

    auto books = std::make_unique<MarketBooks<HourlyVwap>>(orders, sys::PageMode::Auto, HourlyVwap(crosses));
    const bool gz = in.size() > 3 && in.compare(in.size() - 3, 3, ".gz") == 0;
    std::function<long(std::byte*, std::size_t)> read;
    int fd = 0;
#ifdef CPEED_HAVE_ZLIB
    gzFile g = nullptr;
#endif
    if (gz) {
#ifdef CPEED_HAVE_ZLIB
        g = gzopen(in.c_str(), "rb");
        if (!g) {
            std::perror(in.c_str());
            return 1;
        }
        gzbuffer(g, 1u << 20);
        read = [&](std::byte* dst, std::size_t n) { return static_cast<long>(gzread(g, dst, static_cast<unsigned>(n))); };
#else
        std::fputs("built without zlib: use  zcat FILE | cpeed_vwap - OUT.csv\n", stderr);
        return 1;
#endif
    } else {
        if (in != "-") {
            fd = ::open(in.c_str(), O_RDONLY);
            if (fd < 0) {
                std::perror(in.c_str());
                return 1;
            }
        }
        read = [&](std::byte* dst, std::size_t n) { return static_cast<long>(::read(fd, dst, n)); };
    }

    const auto t0 = std::chrono::steady_clock::now();
    constexpr std::size_t kBuf = 16u << 20;
    std::vector<std::byte> buf(kBuf);
    std::size_t have = 0;
    std::uint64_t messages = 0, bad = 0;
    for (;;) {
        const long got = read(buf.data() + have, kBuf - have);
        if (got <= 0) break;
        have += static_cast<std::size_t>(got);
        FrameCursor cur(buf.data(), have);
        const std::byte* m;
        std::size_t len;
        while (cur.next(m, len)) {
            bad += dispatch(m, len, *books) == Result::Truncated;
            ++messages;
        }
        std::memmove(buf.data(), buf.data() + cur.consumed(), have - cur.consumed());
        have -= cur.consumed();
    }
#ifdef CPEED_HAVE_ZLIB
    if (g) gzclose(g);
#endif
    if (fd > 0) ::close(fd);
    if (have) std::fprintf(stderr, "warning: %zu trailing bytes (truncated file?)\n", have);

    std::FILE* f = std::fopen(out.c_str(), "w");
    if (!f) {
        std::perror(out.c_str());
        return 1;
    }
    const HourlyVwap& v = books->listener();
    const std::size_t rows = v.write_csv(f, *books);
    std::fclose(f);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const auto& st = books->stats();
    const auto& vs = v.stats();
    std::printf("%s messages, %u symbols in %.1f s; %s rows (symbol x hour) to %s\n", commas(messages).c_str(), st.symbols,
                secs, commas(rows).c_str(), out.c_str());
    std::printf("%s prints, %s shares%s; %s broken trades removed", commas(vs.prints).c_str(), commas(vs.shares).c_str(),
                crosses ? " (crosses included)" : (", " + commas(vs.crosses_skipped) + " crosses left out").c_str(),
                commas(vs.broken).c_str());
    if (vs.broken_unknown) std::printf(" (%s more for prints not counted)", commas(vs.broken_unknown).c_str());
    std::printf("; %s MB of print records\n", commas(v.memory_bytes() >> 20).c_str());
    std::printf("integrity: unknown refs %s, book/table mismatches %s, truncated %s\n", commas(st.unknown_ref).c_str(),
                commas(st.missing_level).c_str(), commas(bad).c_str());
    return st.missing_level == 0 && bad == 0 ? 0 : 1;
}

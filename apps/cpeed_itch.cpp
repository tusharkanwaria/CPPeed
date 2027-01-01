// cpeed_itch: NASDAQ TotalView-ITCH 5.0 feed handler benchmark.
// Builds L3 books for every symbol from a historical NASDAQ file (BinaryFILE framing, raw
// or .gz) or a synthetic day, and reports throughput, per-message latency by message
// type, hardware counters and book integrity checks.
//
//   cpeed_itch 01302019.NASDAQ_ITCH50.gz --top AAPL,MSFT
//   zcat 01302019.NASDAQ_ITCH50.gz | cpeed_itch - --core 2
//   cpeed_itch --synthetic 20000000 --repeat 5
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/itch/synthetic.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/sys/cpu.hpp"
#include "cpeed/sys/memory.hpp"
#include "cpeed/sys/perf.hpp"
#include "cpeed/sys/tsc.hpp"
#ifdef CPEED_HAVE_ZLIB
#include <zlib.h>
#endif

using namespace cpeed;
using namespace cpeed::itch;

namespace {

struct Options {
    std::string input;
    std::size_t synthetic = 0;
    std::uint16_t symbols = 2000;
    std::string write;
    std::size_t orders = OrderKey::kDefaultSlots;
    sys::PageMode pages = sys::PageMode::Auto;
    std::size_t reserve_hugepages = 0;
    bool lock = false;
    int core = -1;
    bool timing = true;
    int prefetch = 8;         // messages ahead; 0 = off
    int prefetch_levels = -1;  // second stage, messages ahead; -1 = prefetch / 4
    std::size_t max_messages = ~std::size_t{0};
    std::uint64_t until_ns = 0;  // stop at this ITCH timestamp (ns since midnight)
    int repeat = 1;
    std::vector<std::string> top;
    std::string json;
    bool hash_table = false;
};

[[noreturn]] void usage() {
    std::fputs(
        "usage: cpeed_itch FILE|-|--synthetic N [options]\n"
        "  FILE                  NASDAQ ITCH 5.0 BinaryFILE (raw: mmap'd; .gz: streamed); - = stdin\n"
        "  --synthetic N         generate a synthetic day of N messages in memory\n"
        "  --symbols N           symbols in the synthetic day (default 2000)\n"
        "  --write FILE          save the synthetic day as a BinaryFILE and exit\n"
        "  --orders N            order table slots (default 16777216; side table: N/4)\n"
        "  --table KIND          direct (default): indexed by reference number | hash: hash table only\n"
        "  --pages MODE          auto (default) | huge | thp | small: order table page size\n"
        "  --reserve-hugepages N reserve N explicit 2 MB pages first (root)\n"
        "  --lock                mlockall: no page faults or swap after warm-up\n"
        "  --core N              pin to core N\n"
        "  --no-timing           no per-message timestamps (pure throughput)\n"
        "  --prefetch K          prefetch the order slot and book K messages ahead (default 8; 0 = off)\n"
        "  --prefetch-levels N   prefetch the book's top levels N messages ahead (default K/4)\n"
        "  --max N               stop after N messages\n"
        "  --until HH:MM:SS      stop at this time of the trading day (books as of then)\n"
        "  --repeat K            in-memory inputs: run K times, report the fastest\n"
        "  --top SYM[,SYM]       print the final book of these symbols\n"
        "  --json FILE           write the results as JSON\n"
        "(hourly VWAP per symbol: cpeed_vwap)\n",
        stderr);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) usage();
            return argv[++i];
        };
        if (a == "--synthetic") o.synthetic = std::stoull(value());
        else if (a == "--symbols") o.symbols = static_cast<std::uint16_t>(std::stoul(value()));
        else if (a == "--write") o.write = value();
        else if (a == "--orders") o.orders = std::stoull(value());
        else if (a == "--pages") {
            const std::string v = value();
            o.pages = v == "huge" ? sys::PageMode::Explicit
                    : v == "thp"  ? sys::PageMode::Transparent
                    : v == "small" ? sys::PageMode::Small
                                   : sys::PageMode::Auto;
        } else if (a == "--reserve-hugepages") o.reserve_hugepages = std::stoull(value());
        else if (a == "--lock") o.lock = true;
        else if (a == "--core") o.core = std::stoi(value());
        else if (a == "--no-timing") o.timing = false;
        else if (a == "--prefetch") o.prefetch = std::stoi(value());
        else if (a == "--prefetch-levels") o.prefetch_levels = std::stoi(value());
        else if (a == "--max") o.max_messages = std::stoull(value());
        else if (a == "--until") {
            const std::string v = value();
            unsigned h = 0, m = 0;
            double sec = 0;
            if (std::sscanf(v.c_str(), "%u:%u:%lf", &h, &m, &sec) < 2) usage();
            o.until_ns = (static_cast<std::uint64_t>(h) * 3600 + m * 60) * 1'000'000'000ull +
                         static_cast<std::uint64_t>(sec * 1e9);
        }
        else if (a == "--repeat") o.repeat = std::max(1, std::stoi(value()));
        else if (a == "--top") {
            std::string v = value();
            for (std::size_t p = 0; p <= v.size();) {
                const std::size_t q = std::min(v.find(',', p), v.size());
                if (q > p) o.top.push_back(v.substr(p, q - p));
                p = q + 1;
            }
        } else if (a == "--json") o.json = value();
        else if (a == "--table") {
            const std::string k = value();
            if (k != "direct" && k != "hash") usage();
            o.hash_table = k == "hash";
        } else if (a == "-h" || a == "--help") usage();
        else if (o.input.empty() && (a == "-" || a[0] != '-')) o.input = a;
        else usage();
    }
    if (o.input.empty() && !o.synthetic) usage();
    return o;
}

// Per-message cost by message family.
enum Family : int { FAdd, FDelete, FCancel, FExecute, FReplace, FOther, kFamilies };
constexpr std::array<const char*, kFamilies> kFamilyNames{"add (A/F)", "delete (D)", "cancel (X)", "execute (E/C)",
                                                          "replace (U)", "other"};
constexpr std::array<std::uint8_t, 256> kFamilyOf = [] {
    std::array<std::uint8_t, 256> f{};
    f.fill(FOther);
    f['A'] = f['F'] = FAdd;
    f['D'] = FDelete;
    f['X'] = FCancel;
    f['E'] = f['C'] = FExecute;
    f['U'] = FReplace;
    return f;
}();
struct Run {
    std::array<std::uint64_t, 256> by_type{};
    std::array<LatencyHistogram, kFamilies> lat{};
    LatencyHistogram all;
    std::uint64_t messages = 0, bytes = 0, truncated = 0, unknown = 0;
    std::uint64_t handler_ticks = 0;  // time inside the parse/book loop, I/O excluded
    double wall_s = 0;
    bool stop = false;
    std::uint64_t last_ts = 0;  // ITCH timestamp of the last message processed
};

template <bool Timing, bool Until, class Books>
std::size_t process(const std::byte* p, std::size_t n, Books& books, Run& run, int prefetch, int near_distance,
                    std::size_t max, std::uint64_t until) {
    FrameCursor cur(p, n), ahead(p, n), near(p, n);
    const std::byte* am;
    std::size_t alen;
    for (int k = 0; k < prefetch && ahead.next(am, alen); ++k) {
    }
    for (int k = 0; k < near_distance && near.next(am, alen); ++k) {
    }
    const std::byte* m;
    std::size_t len;
    const std::uint64_t t0 = sys::rdtsc();
    std::uint64_t prev = t0;
    while (run.messages < max && cur.next(m, len)) {
        // Software prefetch of the order-table slot of the message `prefetch` ahead: the
        // table is far larger than the caches, so without it most E/X/D/U lookups stall.
        // Two-stage software prefetch: `prefetch` messages ahead, the order-table slot(s)
        // and the book; a quarter of that ahead, the book's best levels (which needs the
        // book itself in cache to find them).
        if (prefetch > 0 || near_distance > 0) {
            if (prefetch > 0 && ahead.next(am, alen)) books.prefetch_message(am, alen);
            if (near_distance > 0 && near.next(am, alen)) books.prefetch_levels(am, alen);
        }
        const auto type = static_cast<unsigned char>(m[0]);
        if constexpr (Until) {
            if (len >= 11) {
                const std::uint64_t ts = sys::load_be48(m + 5);
                if (ts >= until) {
                    run.stop = true;
                    break;
                }
                run.last_ts = ts;
            }
        }
        const Result r = dispatch(m, len, books);
        ++run.by_type[type];
        ++run.messages;
        if (r != Result::Ok) [[unlikely]] {
            if (r == Result::Truncated) ++run.truncated;
            else ++run.unknown;
        }
        if constexpr (Timing) {
            const std::uint64_t t = sys::rdtsc();  // one read per message: delta = this message
            run.lat[kFamilyOf[type]].record(t - prev);
            prev = t;
        }
    }
    run.handler_ticks += sys::rdtsc() - t0;
    run.bytes += cur.consumed();
    if (run.messages >= max) run.stop = true;
    return cur.consumed();
}

int near(const Options& o) { return o.prefetch_levels >= 0 ? o.prefetch_levels : o.prefetch / 4; }

template <class Books>
std::size_t process_any(const std::byte* p, std::size_t n, Books& books, Run& run, const Options& o) {
    if (o.until_ns)
        return o.timing ? process<true, true>(p, n, books, run, o.prefetch, near(o), o.max_messages, o.until_ns)
                        : process<false, true>(p, n, books, run, o.prefetch, near(o), o.max_messages, o.until_ns);
    return o.timing ? process<true, false>(p, n, books, run, o.prefetch, near(o), o.max_messages, 0)
                    : process<false, false>(p, n, books, run, o.prefetch, near(o), o.max_messages, 0);
}

// The order table: direct-mapped by reference (default) or the hash table alone.
using Books = MarketBooks<>;
using HashBooks = MarketBooks<NoListener, HashOrderTable>;

// Streams a .gz file or stdin through a fixed buffer; frames split across reads are
// carried over to the next read.
template <class Read, class Books>
void stream(Read&& read, Books& books, Run& run, const Options& o) {
    constexpr std::size_t kBuf = 16u << 20;
    std::vector<std::byte> buf(kBuf);
    std::size_t have = 0;
    while (!run.stop) {
        const long got = read(buf.data() + have, kBuf - have);
        if (got <= 0) break;
        have += static_cast<std::size_t>(got);
        const std::size_t used = process_any(buf.data(), have, books, run, o);
        std::memmove(buf.data(), buf.data() + used, have - used);
        have -= used;
    }
    if (have && !run.stop) std::fprintf(stderr, "warning: %zu trailing bytes (truncated file?)\n", have);
}

std::string commas(std::uint64_t v) {
    std::string s = std::to_string(v);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}

double px(std::uint64_t p) { return static_cast<double>(p) / 10'000.0; }

template <class Books>
void print_book(const Books& books, const std::string& sym) {
    const std::uint16_t loc = books.locate_of(sym);
    if (!loc) {
        std::printf("\n%s: not in the stock directory\n", sym.c_str());
        return;
    }
    const Book& b = books.book(loc);
    std::printf("\n%s (locate %u): %s shares traded in %s prints, VWAP %.4f, last %.4f, state %c\n", sym.c_str(), loc,
                commas(b.volume).c_str(), commas(b.trades).c_str(),
                b.volume ? static_cast<double>(b.notional) / static_cast<double>(b.volume) / 10'000.0 : 0.0,
                px(b.last_price), b.trading_state);
    std::printf("  %10s %8s %12s | %-12s %-8s %-10s\n", "bid shares", "orders", "bid", "ask", "orders", "ask shares");
    for (std::size_t k = 0; k < 5; ++k) {
        const bool hb = k < b.bids.depth(), ha = k < b.asks.depth();
        if (!hb && !ha) break;
        char l[64] = "", r[64] = "";
        if (hb) std::snprintf(l, sizeof l, "%10llu %8u %12.4f", static_cast<unsigned long long>(b.bids.level(k).shares),
                              b.bids.level(k).orders, px(b.bids.level(k).price));
        if (ha) std::snprintf(r, sizeof r, "%-12.4f %-8u %-10llu", px(b.asks.level(k).price), b.asks.level(k).orders,
                              static_cast<unsigned long long>(b.asks.level(k).shares));
        std::printf("  %32s | %s\n", l, r);
    }
}

}  // namespace

// Order-independent fingerprint of the final state: two runs that agree on it built
// the same books and hold the same live orders.
template <class Books>
std::uint64_t digest(const Books& books) {
    auto mix = [](std::uint64_t h, std::uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h * 0xff51afd7ed558ccdull;
    };
    std::uint64_t h = 0;
    for (std::size_t loc = 0; loc < Books::kLocates; ++loc) {
        const Book& b = books.book(static_cast<std::uint16_t>(loc));
        if (!b.listed) continue;
        h = mix(h, loc);
        for (std::size_t k = 0; k < b.bids.depth(); ++k)
            h = mix(mix(mix(h, b.bids.level(k).price), b.bids.level(k).orders), b.bids.level(k).shares);
        h = mix(h, 0xB1D);
        for (std::size_t k = 0; k < b.asks.depth(); ++k)
            h = mix(mix(mix(h, b.asks.level(k).price), b.asks.level(k).orders), b.asks.level(k).shares);
        h = mix(mix(mix(mix(h, b.volume), b.notional), b.trades), b.last_price);
    }
    std::uint64_t orders = 0;  // a sum of per-order hashes: independent of table order
    books.orders().for_each([&](const OrderSlot& o) { orders += mix(mix(mix(0, o.key), o.price), o.shares); });
    const auto& st = books.stats();
    for (std::uint64_t v : {st.unknown_ref, st.duplicate_ref, st.over_execution, st.missing_level, st.crossed_updates,
                            st.top_changes, std::uint64_t{st.symbols}})
        h = mix(h, v);
    return mix(h, orders);
}

template <class Books>
bool replay(const Options& o, const std::byte* mapped, std::size_t mapped_len, bool gz) {
    const sys::TscClock clock;
    const double tpn = clock.ticks_per_ns();
    std::uint64_t ts_cost = ~0ull;
    for (int k = 0; k < 1000; ++k) {
        const std::uint64_t a = sys::rdtsc(), b = sys::rdtsc();
        ts_cost = std::min(ts_cost, b - a);
    }
    if (o.lock && !sys::lock_memory()) std::fprintf(stderr, "warning: mlockall failed (needs CAP_IPC_LOCK)\n");

    Run best;
    std::unique_ptr<Books> books;
    sys::PerfCounters perf;
    sys::PerfCounters::Sample counters;
    const int repeats = mapped ? o.repeat : 1;
    for (int rep = 0; rep < repeats; ++rep) {
        books = std::make_unique<Books>(o.orders, o.pages);
        Run run;
        const auto w0 = std::chrono::steady_clock::now();
        perf.start();
        if (mapped) {
            process_any(mapped, mapped_len, *books, run, o);
        } else if (gz) {
#ifdef CPEED_HAVE_ZLIB
            gzFile g = gzopen(o.input.c_str(), "rb");
            if (!g) {
                std::perror(o.input.c_str());
                return false;
            }
            gzbuffer(g, 1u << 20);
            stream([&](std::byte* dst, std::size_t n) { return static_cast<long>(gzread(g, dst, static_cast<unsigned>(n))); },
                   *books, run, o);
            gzclose(g);
#else
            std::fputs("built without zlib: use  zcat FILE | cpeed_itch -\n", stderr);
            return false;
#endif
        } else {
            stream([&](std::byte* dst, std::size_t n) { return static_cast<long>(::read(0, dst, n)); }, *books, run, o);
        }
        const auto s = perf.stop();
        run.wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
        if (rep == 0 || run.handler_ticks < best.handler_ticks) {
            best = run;
            counters = s;
        }
    }
    Run& run = best;
    for (const auto& h : run.lat) run.all.merge(h);

    const double handler_s = static_cast<double>(run.handler_ticks) / tpn / 1e9;
    const double mps = static_cast<double>(run.messages) / handler_s;
    const auto& st = books->stats();
    const auto& ot = books->orders();
    std::printf("machine: %s\n", sys::machine_report().summary().c_str());
    std::printf("TSC: %.3f GHz, invariant %s, timestamp read %.1f ns\n", clock.ghz(), sys::tsc_is_invariant() ? "yes" : "no",
                static_cast<double>(ts_cost) / tpn);
    std::printf("input: %s, %s bytes, %s messages, %u symbols%s\n",
                o.synthetic ? "synthetic day" : o.input.c_str(), commas(run.bytes).c_str(), commas(run.messages).c_str(),
                st.symbols, repeats > 1 ? (", best of " + std::to_string(repeats)).c_str() : "");
    std::printf("handler time: %.3f s = %.1f M msgs/s, %.1f ns/msg mean (parse + book update; I/O excluded)\n",
                handler_s, mps / 1e6, handler_s * 1e9 / static_cast<double>(run.messages));
    std::printf("wall time: %.3f s including I/O%s\n", run.wall_s, gz ? " and decompression" : "");
    if (o.until_ns) {
        const std::uint64_t t = run.last_ts / 1'000'000'000ull;
        std::printf("stopped at %02llu:%02llu:%02llu (--until): books below are as of that time\n",
                    static_cast<unsigned long long>(t / 3600), static_cast<unsigned long long>(t / 60 % 60),
                    static_cast<unsigned long long>(t % 60));
    }
    if (o.timing) {
        std::printf("\nper-message latency, ns (one TSC read per message; includes ~%.0f ns of timestamp cost):\n",
                    static_cast<double>(ts_cost) / tpn);
        std::printf("| message | count | share | p50 | p90 | p99 | p99.9 | p99.99 | max |\n|---|---|---|---|---|---|---|---|---|\n");
        auto row = [&](const char* name, const LatencyHistogram& h) {
            if (!h.count()) return;
            auto q = [&](double p) { return static_cast<double>(h.percentile(p)) / tpn; };
            std::printf("| %s | %s | %.1f%% | %.0f | %.0f | %.0f | %.0f | %.0f | %.0f |\n", name, commas(h.count()).c_str(),
                        100.0 * static_cast<double>(h.count()) / static_cast<double>(run.messages), q(50), q(90), q(99),
                        q(99.9), q(99.99), static_cast<double>(h.max()) / tpn);
        };
        for (int f = 0; f < kFamilies; ++f) row(kFamilyNames[static_cast<std::size_t>(f)], run.lat[static_cast<std::size_t>(f)]);
        row("all", run.all);
    }
    std::printf("\nhardware counters per message: %s\n",
                sys::PerfCounters::describe(counters, static_cast<double>(run.messages)).c_str());
    std::printf("order table (%s): capacity %s, peak %s live orders, %s live at end, %zu rehash(es), %s, %s MB, %s MB on huge pages\n",
                o.hash_table ? "hash" : "direct-mapped", commas(ot.capacity()).c_str(), commas(ot.peak()).c_str(),
                commas(ot.size()).c_str(), ot.rehashes(), sys::to_string(ot.memory().kind()),
                commas(ot.memory().size() >> 20).c_str(), commas(ot.memory().huge_bytes() >> 20).c_str());
    if constexpr (requires { ot.side(); })
        std::printf("side table (orders that outlived their slot, or arrived out of order): %s moved there, peak %s, "
                    "%s at end, capacity %s\n",
                    commas(ot.moved_aside()).c_str(), commas(ot.side().peak()).c_str(), commas(ot.side().size()).c_str(),
                    commas(ot.side().capacity()).c_str());
    std::printf("state digest (every book level, print and live order): %016llx\n",
                static_cast<unsigned long long>(digest(*books)));
    std::printf("integrity: unknown refs %s, duplicate refs %s, over-executions %s, book/table mismatches %s, "
                "crossed after %s of %s top-of-book changes, truncated %s, unknown types %s\n",
                commas(st.unknown_ref).c_str(), commas(st.duplicate_ref).c_str(), commas(st.over_execution).c_str(),
                commas(st.missing_level).c_str(), commas(st.crossed_updates).c_str(), commas(st.top_changes).c_str(),
                commas(run.truncated).c_str(), commas(run.unknown).c_str());
    if (st.crossed_updates) {
        std::printf("crossed top-of-book updates by hour (ITCH time):");
        for (int h = 0; h < 24; ++h)
            if (st.crossed_by_hour[static_cast<std::size_t>(h)])
                std::printf(" %02d:00 %u", h, st.crossed_by_hour[static_cast<std::size_t>(h)]);
        std::printf("\n");
    }
    std::printf("message types:");
    for (int t = 0; t < 256; ++t)
        if (run.by_type[static_cast<std::size_t>(t)])
            std::printf(" %c=%s", t, commas(run.by_type[static_cast<std::size_t>(t)]).c_str());
    std::printf("\n");
    for (const auto& s : o.top) print_book(*books, s);

    if (!o.json.empty()) {
        FILE* f = std::fopen(o.json.c_str(), "w");
        if (f) {
            std::fprintf(f, "{\n \"input\": \"%s\",\n \"messages\": %llu,\n \"bytes\": %llu,\n \"symbols\": %u,\n",
                         o.synthetic ? "synthetic" : o.input.c_str(), static_cast<unsigned long long>(run.messages),
                         static_cast<unsigned long long>(run.bytes), st.symbols);
            std::fprintf(f, " \"handler_seconds\": %.4f,\n \"msgs_per_second\": %.0f,\n \"ns_per_msg\": %.2f,\n \"wall_seconds\": %.3f,\n",
                         handler_s, mps, handler_s * 1e9 / static_cast<double>(run.messages), run.wall_s);
            if (o.timing)
                std::fprintf(f, " \"latency_ns\": {\"p50\": %.0f, \"p90\": %.0f, \"p99\": %.0f, \"p99_9\": %.0f, \"p99_99\": %.0f, \"max\": %.0f},\n",
                             static_cast<double>(run.all.percentile(50)) / tpn, static_cast<double>(run.all.percentile(90)) / tpn,
                             static_cast<double>(run.all.percentile(99)) / tpn, static_cast<double>(run.all.percentile(99.9)) / tpn,
                             static_cast<double>(run.all.percentile(99.99)) / tpn, static_cast<double>(run.all.max()) / tpn);
            std::fprintf(f, " \"peak_live_orders\": %zu,\n \"unknown_refs\": %llu,\n \"book_mismatches\": %llu,\n \"crossed_updates\": %llu,\n",
                         ot.peak(), static_cast<unsigned long long>(st.unknown_ref),
                         static_cast<unsigned long long>(st.missing_level), static_cast<unsigned long long>(st.crossed_updates));
            std::fprintf(f, " \"machine\": \"%s\"\n}\n", sys::machine_report().summary().c_str());
            std::fclose(f);
        }
    }
    const bool clean = st.missing_level == 0 && run.truncated == 0;
    return clean;
}

int main(int argc, char** argv) {
    const Options o = parse(argc, argv);
    if (o.core >= 0 && !sys::pin_thread(o.core)) std::fprintf(stderr, "warning: could not pin to core %d\n", o.core);
    if (o.reserve_hugepages) std::fprintf(stderr, "huge pages free: %zu\n", sys::reserve_hugepages(o.reserve_hugepages));

    std::vector<std::byte> memory;  // synthetic data
    const std::byte* mapped = nullptr;
    std::size_t mapped_len = 0;
    if (o.synthetic) {
        SyntheticConfig cfg;
        cfg.messages = o.synthetic;
        cfg.symbols = o.symbols;
        std::fprintf(stderr, "generating a synthetic day: %s messages, %u symbols...\n", commas(o.synthetic).c_str(), o.symbols);
        memory = SyntheticDay(cfg).generate();
        if (!o.write.empty()) {
            FILE* f = std::fopen(o.write.c_str(), "wb");
            if (!f || std::fwrite(memory.data(), 1, memory.size(), f) != memory.size()) {
                std::perror(o.write.c_str());
                return 1;
            }
            std::fclose(f);
            std::fprintf(stderr, "wrote %s (%s bytes)\n", o.write.c_str(), commas(memory.size()).c_str());
            return 0;
        }
        mapped = memory.data();
        mapped_len = memory.size();
    }
    const bool gz = o.input.size() > 3 && o.input.compare(o.input.size() - 3, 3, ".gz") == 0;
    int fd = -1;
    if (!o.synthetic && o.input != "-" && !gz) {
        fd = ::open(o.input.c_str(), O_RDONLY);
        struct stat st{};
        if (fd < 0 || fstat(fd, &st) != 0) {
            std::perror(o.input.c_str());
            return 1;
        }
        mapped_len = static_cast<std::size_t>(st.st_size);
        void* p = mmap(nullptr, mapped_len, PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
        if (p == MAP_FAILED) {
            std::perror("mmap");
            return 1;
        }
        madvise(p, mapped_len, MADV_SEQUENTIAL);
        mapped = static_cast<const std::byte*>(p);
    }

    const bool clean = o.hash_table ? replay<HashBooks>(o, mapped, mapped_len, gz) : replay<Books>(o, mapped, mapped_len, gz);
    if (fd >= 0) {
        munmap(const_cast<std::byte*>(mapped), mapped_len);
        ::close(fd);
    }
    return clean ? 0 : 1;
}

// cpeed_md_reader: a second process consuming the book updates that cpeed_t2t publishes
// to shared memory (--shm). Measures publish -> read latency across processes (both
// sides read the same TSC) and shows the seqlock top-of-book table for a few symbols.
//
//   cpeed_t2t --shm /cpeed_md ...    &    cpeed_md_reader /cpeed_md --core 1
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include "cpeed/ipc/market_data.hpp"
#include "cpeed/ipc/shm.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/sys/cpu.hpp"
#include "cpeed/sys/tsc.hpp"

using namespace cpeed;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fputs("usage: cpeed_md_reader NAME [--core N] [--seconds S] [--locate L]\n", stderr);
        return 2;
    }
    const std::string name = argv[1];
    int core = -1;
    double seconds = 30;
    int show = 1;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--core") core = std::stoi(argv[i + 1]);
        else if (a == "--seconds") seconds = std::stod(argv[i + 1]);
        else if (a == "--locate") show = std::stoi(argv[i + 1]);
    }
    if (core >= 0) sys::pin_thread(core);
    ipc::Shared<ipc::MarketShm> shm;
    for (int k = 0; k < 200 && !shm; ++k) {  // wait for the publisher to create it
        shm = ipc::Shared<ipc::MarketShm>::open(name);
        if (!shm) usleep(50'000);
    }
    if (!shm) {
        std::fprintf(stderr, "cannot open shared memory %s\n", name.c_str());
        return 1;
    }
    const sys::TscClock clock;
    auto reader = decltype(shm->updates)::Reader(shm->updates);
    LatencyHistogram lat;
    std::uint64_t tops = 0, trades = 0, overruns = 0, last_seq = 0, out_of_order = 0;
    const std::uint64_t start = sys::rdtsc(), limit = clock.from_ns(static_cast<std::uint64_t>(seconds * 1e9));
    std::uint64_t idle_since = 0;
    ipc::BookUpdate u;
    while (sys::rdtsc() - start < limit) {
        const int st = reader.poll(u);
        if (st == 1) {
            const std::uint64_t now = sys::rdtsc();
            lat.record(now - u.publish_tsc);
            if (u.seq < last_seq) ++out_of_order;
            last_seq = u.seq;
            (u.kind == 'T' ? tops : trades)++;
            idle_since = 0;
        } else if (st < 0) {
            ++overruns;
        } else {
            if (!idle_since) idle_since = sys::rdtsc();
            // Publisher gone quiet for 2 s after we have seen data: done.
            if (tops + trades > 0 && clock.to_ns(sys::rdtsc() - idle_since) > 2'000'000'000ull) break;
            sys::cpu_relax();
        }
    }
    std::printf("md reader: %llu top-of-book updates, %llu trades, %llu overruns (%llu updates lost), %llu out of order\n",
                static_cast<unsigned long long>(tops), static_cast<unsigned long long>(trades),
                static_cast<unsigned long long>(overruns), static_cast<unsigned long long>(reader.lost()),
                static_cast<unsigned long long>(out_of_order));
    if (lat.count()) std::printf("  publish -> read across processes, ns: %s\n", lat.summary(clock.ticks_per_ns()).c_str());
    const ipc::TopOfBook t = shm->tops[show].load();
    std::printf("  top of book, locate %d: bid %u x %llu, ask %u x %llu (seqlock version %llu)\n", show, t.bid_price,
                static_cast<unsigned long long>(t.bid_shares), t.ask_price, static_cast<unsigned long long>(t.ask_shares),
                static_cast<unsigned long long>(shm->tops[show].version()));
    return out_of_order == 0 ? 0 : 1;
}

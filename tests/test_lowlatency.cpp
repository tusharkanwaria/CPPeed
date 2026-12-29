// Infrastructure for the low-latency path: MoldUDP64 arbitration and recovery, SoupBinTCP
// framing, OUCH 4.2 encoding, the seqlock and broadcast ring (threads and processes), the
// async logger, UDP/epoll/io_uring/TCP on loopback, huge-page buffers and the histogram.
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "cpeed/ipc/broadcast_ring.hpp"
#include "cpeed/ipc/seqlock.hpp"
#include "cpeed/ipc/shm.hpp"
#include "cpeed/log/async_logger.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/mold/moldudp64.hpp"
#include "cpeed/net/epoll.hpp"
#include "cpeed/net/tcp.hpp"
#include "cpeed/net/udp.hpp"
#include "cpeed/net/uring.hpp"
#include "cpeed/ouch/ouch42.hpp"
#include "cpeed/ouch/soupbintcp.hpp"
#include "cpeed/sys/memory.hpp"
#include "cpeed/sys/perf.hpp"
#include "cpeed/sys/sanitizer.hpp"
#include "cpeed/sys/tsc.hpp"

using namespace cpeed;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

std::vector<std::byte> message(std::uint64_t seq) {
    // Variable-length payload that encodes its own sequence number.
    std::vector<std::byte> m(9 + seq % 23);
    sys::store_be64(m.data(), seq);
    m[8] = static_cast<std::byte>(seq & 0xFF);
    return m;
}

void test_mold_packets() {
    mold::PacketBuilder b(mold::make_session("SESSION01"), 200);
    b.begin(41);
    std::uint64_t seq = 41;
    while (true) {
        auto m = message(seq);
        if (!b.add(m.data(), m.size())) break;
        ++seq;
    }
    CHECK(b.count() == seq - 41 && b.size() <= 200 && b.count() > 3);
    mold::PacketView v;
    CHECK(mold::parse(b.data(), b.size(), v));
    CHECK(v.seq == 41 && v.count == b.count() && v.session == mold::make_session("SESSION01"));
    std::uint64_t expect = 41;
    bool ok = true;
    CHECK(mold::for_each_message(v, [&](const std::byte* m, std::size_t len, std::uint64_t s) {
        ok = ok && s == expect && sys::load_be64(m) == s && len == 9 + s % 23;
        ++expect;
    }));
    CHECK(ok && expect == seq);
    // A message block that runs past the end of the datagram is rejected before
    // anything is delivered.
    int delivered = 0;
    CHECK(!mold::for_each_message(mold::PacketView{v.session, v.seq, v.count, v.blocks, v.blocks_len - 1},
                                  [&](const std::byte*, std::size_t, std::uint64_t) { ++delivered; }));
    CHECK(delivered == 0);
    b.end_of_session(99);
    CHECK(mold::parse(b.data(), b.size(), v) && v.end_of_session() && v.seq == 99 && v.messages() == 0);
    mold::Request r{mold::make_session("S"), 1234, 77}, r2;
    std::byte rb[20];
    CHECK(r.encode(rb) == 20 && mold::Request::decode(rb, 20, r2) && r2.seq == 1234 && r2.count == 77);
}

// Two lossy, reordering, duplicating lines plus a re-request server: every message must
// come out exactly once, in order.
void test_mold_arbitration() {
    constexpr std::uint64_t kMessages = 20'000;
    const auto session = mold::make_session("ARB");
    std::vector<std::vector<std::byte>> packets;  // the stream as published
    std::vector<std::pair<std::uint64_t, std::uint16_t>> ranges;
    std::map<std::uint64_t, std::vector<std::byte>> by_seq;  // the server's history
    mold::PacketBuilder b(session, 300);
    std::uint64_t seq = 1;
    while (seq <= kMessages) {
        b.begin(seq);
        while (seq <= kMessages) {
            auto m = message(seq);
            if (!b.add(m.data(), m.size())) break;
            by_seq[seq] = m;
            ++seq;
        }
        packets.emplace_back(b.data(), b.data() + b.size());
    }
    b.heartbeat(kMessages + 1);
    const std::vector<std::byte> heartbeat(b.data(), b.data() + b.size());

    std::mt19937_64 rng(3);
    struct Arrival {
        std::uint64_t t;
        std::vector<std::byte> bytes;
    };
    std::vector<Arrival> arrivals;
    std::uint64_t t = 0;
    for (const auto& p : packets) {
        t += 1000;
        for (int line = 0; line < 2; ++line) {
            if (rng() % 100 < 8) continue;  // 8% loss per line
            const std::uint64_t jitter = rng() % 3000;  // reordering within ~3 packets
            arrivals.push_back({t + jitter, p});
            if (rng() % 100 < 2) arrivals.push_back({t + jitter + 10, p});  // duplicate
        }
    }
    std::stable_sort(arrivals.begin(), arrivals.end(), [](const Arrival& a, const Arrival& c) { return a.t < c.t; });
    // The last packets are lost on both lines; only the heartbeat reveals the gap.
    arrivals.push_back({t + 100'000, heartbeat});

    mold::Receiver::Config cfg;
    cfg.arbitration_ns = 5'000;
    cfg.retry_ns = 50'000;
    mold::Receiver rx(cfg);
    std::uint64_t next = 1;
    bool in_order = true;
    auto sink = [&](const std::byte* m, std::size_t len, std::uint64_t s) {
        in_order = in_order && s == next && sys::load_be64(m) == s && len == 9 + s % 23;
        ++next;
    };
    std::deque<Arrival> retrans;
    auto serve = [&](std::uint64_t now) {
        mold::Request r;
        if (!rx.request_due(now, r)) return;
        mold::PacketBuilder rb(session, 300);
        std::uint64_t s = r.seq;
        const std::uint64_t end = r.seq + r.count;
        while (s < end) {
            rb.begin(s);
            while (s < end && rb.add(by_seq[s].data(), by_seq[s].size())) ++s;
            retrans.push_back({now + 20'000, {rb.data(), rb.data() + rb.size()}});
        }
    };
    std::size_t i = 0;
    for (std::uint64_t now = 0; now < t + 10'000'000 && next <= kMessages; now += 500) {
        while (i < arrivals.size() && arrivals[i].t <= now) {
            rx.on_packet(arrivals[i].bytes.data(), arrivals[i].bytes.size(), now, sink);
            ++i;
        }
        while (!retrans.empty() && retrans.front().t <= now) {
            rx.on_packet(retrans.front().bytes.data(), retrans.front().bytes.size(), now, sink);
            retrans.pop_front();
        }
        serve(now);
    }
    CHECK(in_order);
    CHECK(next == kMessages + 1);
    CHECK(!rx.in_gap());
    const auto& st = rx.stats();
    CHECK(st.delivered == kMessages);
    CHECK(st.duplicate_packets > 0 && st.buffered_packets > 0 && st.requests > 0);
    CHECK(st.malformed == 0 && st.wrong_session == 0);
}

void test_soup_and_ouch() {
    std::byte buf[256];
    std::size_t n = soup::login_request(buf, "USER", "PASSWORD12345", "", 1);
    CHECK(n == 49 && sys::load_be16(buf) == 47 && static_cast<char>(buf[2]) == 'L');
    soup::Login login;
    CHECK(soup::Login::decode(buf + 3, n - 3, login) && login.user == "USER" && login.pass == "PASSWORD12" && login.seq == 1);
    // A stream of packets split at every possible point reassembles exactly.
    std::vector<std::byte> stream(buf, buf + n);
    n = soup::login_accepted(buf, "SESS1", 42);
    stream.insert(stream.end(), buf, buf + n);
    ouch::EnterOrder o;
    o.token = ouch::text<14>("T0000000000042");
    o.side = 'B';
    o.shares = 100;
    o.stock = ouch::text<8>("AAPL");
    o.price = 1'654'500;
    o.firm = ouch::text<4>("FIRM");
    std::byte ob[128];
    CHECK(o.encode(ob) == 49);
    n = soup::write_packet(buf, soup::type::UnsequencedData, ob, 49);
    stream.insert(stream.end(), buf, buf + n);
    n = soup::write_packet(buf, soup::type::ClientHeartbeat);
    stream.insert(stream.end(), buf, buf + n);
    for (std::size_t split = 0; split <= stream.size(); ++split) {
        soup::Framer f(128);
        std::vector<char> types;
        ouch::EnterOrder got{};
        auto feed = [&](std::size_t from, std::size_t to) {
            while (from < to) {  // like recv(): at most the free space per read
                std::byte* w = f.write_ptr();
                const std::size_t k = std::min(to - from, f.write_space());
                std::memcpy(w, stream.data() + from, k);
                f.commit(k);
                from += k;
                char t;
                const std::byte* p;
                std::size_t len;
                while (f.next(t, p, len)) {
                    types.push_back(t);
                    if (t == soup::type::UnsequencedData) ouch::EnterOrder::decode(p, len, got);
                }
            }
        };
        feed(0, split);
        feed(split, stream.size());
        if (types != std::vector<char>{'L', 'A', 'U', 'R'} || got.price != 1'654'500 || got.token != o.token) {
            CHECK(false);
            break;
        }
    }
    // OUCH 4.2 lengths and round trips.
    ouch::Accepted a = ouch::Accepted::from(o, 123, 987654321), a2;
    CHECK(a.encode(ob) == 66 && ouch::Accepted::decode(ob, 66, a2) && a2.order_ref == 987654321 && a2.price == o.price &&
          a2.token == o.token && a2.timestamp == 123 && a2.shares == 100);
    ouch::Executed e, e2;
    e.token = o.token;
    e.shares = 40;
    e.price = 1'654'400;
    e.match = 77;
    CHECK(e.encode(ob) == 40 && ouch::Executed::decode(ob, 40, e2) && e2.shares == 40 && e2.price == 1'654'400 && e2.match == 77);
    ouch::Canceled c, c2;
    c.decrement = 60;
    CHECK(c.encode(ob) == 28 && ouch::Canceled::decode(ob, 28, c2) && c2.decrement == 60 && c2.reason == 'I');
    ouch::Rejected j, j2;
    CHECK(j.encode(ob) == 24 && ouch::Rejected::decode(ob, 24, j2));
    ouch::CancelOrder x, x2;
    x.token = o.token;
    CHECK(x.encode(ob) == 19 && ouch::CancelOrder::decode(ob, 19, x2) && x2.token == o.token);
    ouch::SystemEvent s, s2;
    CHECK(s.encode(ob) == 10 && ouch::SystemEvent::decode(ob, 10, s2));
    CHECK(!ouch::EnterOrder::decode(ob, 48, o));
}

struct Quote {
    std::uint64_t a, b, c, d, e;  // invariant: b = 2a, c = 3a, ...
};

void test_seqlock() {
    auto lock = std::make_unique<ipc::Seqlock<Quote>>();
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> torn{0}, reads{0};
    std::vector<std::thread> readers;
    readers.reserve(2);
    for (int r = 0; r < 2; ++r)
        readers.emplace_back([&] {
            std::uint64_t last = 0;
            while (!done.load(std::memory_order_acquire)) {
                Quote q;
                if (!lock->try_load(q)) continue;
                if (q.b != 2 * q.a || q.c != 3 * q.a || q.d != 4 * q.a || q.e != 5 * q.a || q.a < last) ++torn;
                last = q.a;
                ++reads;
            }
        });
    for (std::uint64_t k = 1; k <= 300'000; ++k) lock->store({k, 2 * k, 3 * k, 4 * k, 5 * k});
    done = true;
    for (auto& t : readers) t.join();
    CHECK(torn == 0);
    CHECK(reads > 0);
    CHECK(lock->version() == 300'000 && lock->load().a == 300'000);
}

using Ring = ipc::BroadcastRing<Quote, 1024>;

void test_broadcast_ring_threads() {
    auto ring = std::make_unique<Ring>();
    constexpr std::uint64_t kN = 300'000;
    std::vector<Ring::Reader> readers{Ring::Reader(*ring), Ring::Reader(*ring)};
    std::atomic<bool> ok{true};
    std::vector<std::thread> ts;
    ts.reserve(2);
    std::vector<std::uint64_t> got(2), lost(2);
    for (int r = 0; r < 2; ++r)
        ts.emplace_back([&, r] {
            Quote q;
            std::uint64_t last = 0;
            while (last < kN) {
                const int st = readers[static_cast<std::size_t>(r)].poll(q);
                if (st != 1) continue;
                if (q.a <= last || q.b != 2 * q.a) ok = false;
                last = q.a;
                ++got[static_cast<std::size_t>(r)];
            }
            lost[static_cast<std::size_t>(r)] = readers[static_cast<std::size_t>(r)].lost();
        });
    for (std::uint64_t k = 1; k <= kN; ++k) ring->publish({k, 2 * k, 3 * k, 4 * k, 5 * k});
    for (auto& t : ts) t.join();
    CHECK(ok);
    for (int r = 0; r < 2; ++r) CHECK(got[static_cast<std::size_t>(r)] + lost[static_cast<std::size_t>(r)] >= kN - Ring::kCapacity);
    // A reader that is lapped reports it and recovers.
    Ring::Reader slow(*ring);
    for (std::uint64_t k = 1; k <= 3 * Ring::kCapacity; ++k) ring->publish({k, 2 * k, 3 * k, 4 * k, 5 * k});
    Quote q;
    CHECK(slow.poll(q) == -1 && slow.lost() > 0);
    int st;
    while ((st = slow.poll(q)) == 1) {
    }
    CHECK(st == 0 && slow.lag() == 0);
}


struct Market {
    Ring ring;
    ipc::Seqlock<Quote> top;
};

void test_shared_memory_processes() {
#ifdef CPEED_TSAN
    std::puts("  (cross-process shared memory test skipped under ThreadSanitizer)");
#else
    const std::string name = "/cpeed_test_" + std::to_string(getpid());
    auto shm = ipc::Shared<Market>::create(name);
    CHECK(static_cast<bool>(shm));
    if (!shm) return;
    constexpr std::uint64_t kN = 200'000;
    const pid_t child = fork();
    if (child == 0) {
        auto view = ipc::Shared<Market>::open(name);
        if (!view) _exit(2);
        Ring::Reader r(view->ring, 0);
        Quote q;
        std::uint64_t last = 0, n = 0;
        while (last < kN) {
            const int st = r.poll(q);
            if (st == 1) {
                if (q.a <= last || q.e != 5 * q.a) _exit(3);
                last = q.a;
                ++n;
            }
        }
        const Quote t = view->top.load();
        _exit(t.b == 2 * t.a && n + r.lost() >= kN - Ring::kCapacity ? 0 : 4);
    }
    usleep(20'000);
    for (std::uint64_t k = 1; k <= kN; ++k) {
        const Quote v{k, 2 * k, 3 * k, 4 * k, 5 * k};
        shm->ring.publish(v);
        shm->top.store(v);
    }
    int status = 0;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(!ipc::Shared<Market>::open("/cpeed_does_not_exist"));
#endif
}

void test_logger() {
    static_assert(log::detail::count_specs("a %d b %5.2f c %llu %% d %s %*d") == 6);
    static_assert(log::detail::count_specs("no args") == 0);
    std::FILE* f = std::tmpfile();
    {
        log::AsyncLogger lg(f);
        for (int k = 0; k < 5000; ++k) CPEED_LOG(lg, "order %d px %.2f sym %s", k, k * 0.5, log::Str("AAPL"));
        CPEED_LOG(lg, "done");
        lg.stop();
        CHECK(lg.written() + lg.dropped() == 5001);
        CHECK(lg.written() > 0);
    }
    std::fseek(f, 0, SEEK_SET);
    char line[256];
    int lines = 0;
    bool seen = false;
    while (std::fgets(line, sizeof line, f)) {
        ++lines;
        if (std::strstr(line, "order 4999 px 2499.50 sym AAPL")) seen = true;
    }
    std::fclose(f);
    CHECK(lines > 0);
    CHECK(seen || lines < 5001);
}

void test_sockets() {
    // Multicast on loopback, batched receive with kernel timestamps.
    net::UdpOptions o;
    std::string err;
    const auto group = net::Endpoint::parse("239.7.7.7:31977");
    net::Fd rx = net::udp_receiver(group, o, &err);
    CHECK(static_cast<bool>(rx));
    net::Fd tx = net::udp_sender(o);
    usleep(200'000);  // let the kernel switch timestamping on (see below)
    const sockaddr_in dst = group.addr();
    for (int k = 0; k < 50; ++k) {
        std::uint64_t v = static_cast<std::uint64_t>(k);
        sendto(tx.get(), &v, sizeof v, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof dst);
    }
    net::UdpBatch batch(16);
    // The kernel turns receive timestamping on asynchronously (a static key flipped from a
    // work queue), so the first packets after the socket option is set may come without
    // one. Require timestamps to be sane when present, and present on some packets.
    int got = 0, stamped_count = 0;
    bool stamped = true, order = true;
    for (int tries = 0; tries < 1000 && got < 50; ++tries) {
        const int n = batch.receive(rx.get());
        for (int i = 0; i < n; ++i) {
            std::uint64_t v;
            std::memcpy(&v, batch.data(i), 8);
            order = order && v == static_cast<std::uint64_t>(got);
            const std::uint64_t now = net::realtime_ns();
            if (batch.kernel_ns(i)) {
                ++stamped_count;
                stamped = stamped && batch.kernel_ns(i) > now - 5'000'000'000ull && batch.kernel_ns(i) <= now;
            }
            ++got;
        }
        if (!n) usleep(1000);
    }
    CHECK(got == 50 && order);
    CHECK(stamped);
    CHECK(stamped_count > 0);

    // epoll dispatch.
    net::EventLoop loop;
    int fired = 0;
    CHECK(loop.add(rx.get(), [](void* c, int, std::uint32_t) { ++*static_cast<int*>(c); }, &fired));
    std::uint64_t v = 1;
    sendto(tx.get(), &v, sizeof v, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof dst);
    for (int k = 0; k < 10 && !fired; ++k) loop.run_once(100);
    CHECK(fired >= 1);
    batch.receive(rx.get());

    // io_uring receive path (skipped where the kernel does not allow io_uring).
    net::UringUdpReceiver ur(8);
    if (!ur.ok()) {
        std::puts("  (io_uring unavailable: skipped)");
    } else {
        const auto ep = net::Endpoint::parse("127.0.0.1:31978");
        net::Fd urx = net::udp_receiver(ep, o, &err);
        CHECK(ur.add_socket(urx.get()));
        const sockaddr_in d2 = ep.addr();
        for (int k = 0; k < 40; ++k) {
            std::uint64_t w = static_cast<std::uint64_t>(k) + 100;
            sendto(tx.get(), &w, sizeof w, 0, reinterpret_cast<const sockaddr*>(&d2), sizeof d2);
        }
        int n = 0;
        bool ok = true, ts_ok = false;
        for (int tries = 0; tries < 2000 && n < 40; ++tries) {
            if (!ur.poll([&](const net::UringUdpReceiver::Packet& p) {
                    std::uint64_t w;
                    std::memcpy(&w, p.data, 8);
                    ok = ok && p.size == 8 && w == static_cast<std::uint64_t>(n) + 100;
                    ts_ok = ts_ok || p.kernel_ns > 0;
                    ++n;
                }))
                usleep(500);
        }
        CHECK(n == 40 && ok);
        CHECK(ts_ok);
    }

    // TCP + SoupBinTCP login handshake on loopback.
    const auto tep = net::Endpoint::parse("127.0.0.1:31979");
    net::Fd lst = net::tcp_listen(tep);
    CHECK(static_cast<bool>(lst));
    net::Fd cli = net::tcp_connect(tep, 5);
    CHECK(static_cast<bool>(cli));
    net::Fd srv;
    for (int k = 0; k < 100 && !srv; ++k) {
        srv = net::tcp_accept(lst.get());
        if (!srv) usleep(1000);
    }
    CHECK(static_cast<bool>(srv));
    std::byte buf[64];
    CHECK(net::send_all(cli.get(), buf, soup::login_request(buf, "u", "p", "", 1)));
    soup::Framer fr;
    char t = 0;
    const std::byte* p;
    std::size_t len;
    for (int k = 0; k < 200; ++k) {
        const ssize_t r = ::recv(srv.get(), fr.write_ptr(), fr.write_space(), 0);
        if (r > 0) fr.commit(static_cast<std::size_t>(r));
        if (fr.next(t, p, len)) break;
        usleep(1000);
    }
    CHECK(t == soup::type::LoginRequest && len == 46);
}

void test_memory_and_counters() {
    for (auto mode : {sys::PageMode::Small, sys::PageMode::Transparent, sys::PageMode::Auto}) {
        auto b = sys::PageBuffer::allocate(3 << 20, mode);
        CHECK(static_cast<bool>(b) && b.size() >= (3u << 20));
        CHECK(static_cast<const unsigned char*>(b.data())[12345] == 0);
        static_cast<unsigned char*>(b.data())[b.size() - 1] = 1;
        if (mode == sys::PageMode::Small) CHECK(b.kind() == sys::PageKind::Small);
        if (b.kind() == sys::PageKind::Transparent) CHECK(reinterpret_cast<std::uintptr_t>(b.data()) % sys::kHugePage == 0);
    }
    const sys::TscClock clock(5);
    CHECK(clock.ghz() > 0.1 && clock.ghz() < 10);
    const std::uint64_t t0 = sys::rdtsc_begin();
    usleep(2000);
    const double ns = clock.to_ns(static_cast<double>(sys::rdtsc_end() - t0));
    CHECK(ns > 1.5e6 && ns < 2e8);
    sys::PerfCounters perf;  // may be unavailable (VMs); must not fail either way
    perf.start();
    const auto s = perf.stop();
    CHECK(!sys::PerfCounters::describe(s, 1).empty());

    LatencyHistogram h;
    h.record_corrected(1000, 100);  // one 1000 ns stall at a 100 ns send interval
    CHECK(h.count() == 10 && h.max() == 1000);
    CHECK(h.percentile(50) >= 400 && h.percentile(50) <= 600);
    LatencyHistogram g;
    g.record(5);
    g.merge(h);
    CHECK(g.count() == 11 && g.percentile(0) == 5);
}

}  // namespace

int main() {
    test_mold_packets();
    test_mold_arbitration();
    test_soup_and_ouch();
    test_seqlock();
    test_broadcast_ring_threads();
    test_shared_memory_processes();
    test_logger();
    test_sockets();
    test_memory_and_counters();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("low-latency infrastructure tests passed");
    return 0;
}

// cpeed_venue: a NASDAQ-style venue on one machine, for end-to-end and tick-to-trade
// tests. Publishes an ITCH 5.0 day (real file or synthetic) as MoldUDP64 on two multicast
// lines (A/B, with optional injected loss), answers retransmission requests, and accepts
// OUCH 4.2 orders over SoupBinTCP, filling IOC orders against the book it publishes.
//
// Tick-to-trade is measured here, wire to wire on this host: from the moment the packet
// carrying the triggering ITCH message left this process to the moment the client's
// order arrived (the client puts the trigger's sequence number in the order token).
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/itch/synthetic.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/mold/moldudp64.hpp"
#include "cpeed/net/tcp.hpp"
#include "cpeed/net/udp.hpp"
#include "cpeed/ouch/ouch42.hpp"
#include "cpeed/ouch/soupbintcp.hpp"
#include "cpeed/sys/cpu.hpp"
#include "cpeed/sys/tsc.hpp"

using namespace cpeed;

namespace {

struct Options {
    std::string itch_file;
    std::size_t synthetic = 0;
    std::uint16_t symbols = 200;
    net::Endpoint line_a = net::Endpoint::parse("239.100.1.1:31001");
    net::Endpoint line_b = net::Endpoint::parse("239.100.1.2:31002");
    net::Endpoint rerequest = net::Endpoint::parse("127.0.0.1:31010");
    net::Endpoint orders = net::Endpoint::parse("127.0.0.1:31020");
    std::string interface = "127.0.0.1";
    double rate = 100'000;  // messages per second
    unsigned packet_messages = 4;
    double loss_a = 0, loss_b = 0;
    double linger_s = 1.0;
    std::size_t max_messages = ~std::size_t{0};
    int core = -1;
    bool wait_for_client = true;
};

[[noreturn]] void usage() {
    std::fputs(
        "usage: cpeed_venue (--itch FILE | --synthetic N) [options]\n"
        "  --symbols N          symbols in the synthetic day (default 200)\n"
        "  --line-a ADDR:PORT   multicast line A (default 239.100.1.1:31001)\n"
        "  --line-b ADDR:PORT   multicast line B (default 239.100.1.2:31002)\n"
        "  --rerequest ADDR:PORT  retransmission server (default 127.0.0.1:31010)\n"
        "  --orders ADDR:PORT   OUCH/SoupBinTCP order entry (default 127.0.0.1:31020)\n"
        "  --interface ADDR     multicast interface (default 127.0.0.1)\n"
        "  --rate N             messages per second (default 100000)\n"
        "  --packet-messages K  at most K messages per packet (default 4)\n"
        "  --loss-a P, --loss-b P  drop this fraction of packets on a line (default 0)\n"
        "  --max N              publish at most N messages\n"
        "  --linger S           keep serving S seconds after the end (default 1)\n"
        "  --no-wait            start publishing without waiting for an order-entry login\n"
        "  --core N             pin to core N\n",
        stderr);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto v = [&]() -> std::string {
            if (i + 1 >= argc) usage();
            return argv[++i];
        };
        if (a == "--itch") o.itch_file = v();
        else if (a == "--synthetic") o.synthetic = std::stoull(v());
        else if (a == "--symbols") o.symbols = static_cast<std::uint16_t>(std::stoul(v()));
        else if (a == "--line-a") o.line_a = net::Endpoint::parse(v());
        else if (a == "--line-b") o.line_b = net::Endpoint::parse(v());
        else if (a == "--rerequest") o.rerequest = net::Endpoint::parse(v());
        else if (a == "--orders") o.orders = net::Endpoint::parse(v());
        else if (a == "--interface") o.interface = v();
        else if (a == "--rate") o.rate = std::stod(v());
        else if (a == "--packet-messages") o.packet_messages = static_cast<unsigned>(std::stoul(v()));
        else if (a == "--loss-a") o.loss_a = std::stod(v());
        else if (a == "--loss-b") o.loss_b = std::stod(v());
        else if (a == "--max") o.max_messages = std::stoull(v());
        else if (a == "--linger") o.linger_s = std::stod(v());
        else if (a == "--no-wait") o.wait_for_client = false;
        else if (a == "--core") o.core = std::stoi(v());
        else usage();
    }
    if (o.itch_file.empty() && !o.synthetic) usage();
    return o;
}

// Sequence number (1-based) -> message bytes, over the framed day buffer.
struct Day {
    const std::byte* data{};
    std::size_t size{};
    std::vector<std::uint64_t> offset;  // offset of each message's length prefix
    std::size_t count() const { return offset.size(); }
    const std::byte* msg(std::uint64_t seq) const { return data + offset[seq - 1] + 2; }
    std::size_t len(std::uint64_t seq) const { return sys::load_be16(data + offset[seq - 1]); }
};

std::uint64_t token_seq(const ouch::Token& t) {
    std::uint64_t v = 0;
    for (std::size_t i = 1; i < t.size(); ++i) {
        if (t[i] < '0' || t[i] > '9') return 0;
        v = v * 10 + static_cast<std::uint64_t>(t[i] - '0');
    }
    return t[0] == 'T' ? v : 0;
}

struct Venue {
    Options o;
    Day day;
    sys::TscClock clock;
    itch::MarketBooks<> books{1u << 20};
    net::Fd tx, req_sock, listen_fd, client;
    soup::Framer framer;
    bool logged_in = false;
    std::uint64_t soup_seq = 1;
    std::vector<std::uint64_t> sent_tsc;  // per message seq: when its packet left
    LatencyHistogram t2t;                 // ticks
    std::uint64_t packets = 0, sent_a = 0, sent_b = 0, dropped_a = 0, dropped_b = 0, requests = 0, retransmitted = 0;
    std::uint64_t orders = 0, executions = 0, ioc_cancels = 0, rejects = 0, bad_tokens = 0;
    std::uint64_t order_ref = 1, match = 1;
    std::uint64_t last_tx_tsc = 0;
    std::mt19937_64 rng{42};
    std::unordered_map<std::uint64_t, std::uint16_t> locates;

    void send_line(const std::byte* p, std::size_t n, const net::Endpoint& ep) {
        const sockaddr_in a = ep.addr();
        sendto(tx.get(), p, n, 0, reinterpret_cast<const sockaddr*>(&a), sizeof a);
    }

    void send_soup(char type, const std::byte* payload, std::size_t n) {
        std::byte buf[128];
        const std::size_t k = soup::write_packet(buf, type, payload, n);
        if (!net::send_all(client.get(), buf, k)) client.reset();
        last_tx_tsc = sys::rdtsc();
        if (type == soup::type::SequencedData) ++soup_seq;
    }

    template <class M>
    void reply(const M& m) {
        std::byte buf[96];
        send_soup(soup::type::SequencedData, buf, m.encode(buf));
    }

    void on_order(const ouch::EnterOrder& e, std::uint64_t rx_tsc) {
        ++orders;
        const std::uint64_t trigger = token_seq(e.token);
        if (trigger && trigger <= sent_tsc.size() && sent_tsc[trigger - 1]) t2t.record(rx_tsc - sent_tsc[trigger - 1]);
        else ++bad_tokens;
        const std::uint64_t ts = clock.to_ns(sys::rdtsc());
        std::uint64_t key;
        std::memcpy(&key, e.stock.data(), 8);
        auto it = locates.find(key);
        if (it == locates.end()) {  // first order in this symbol: look it up once
            std::uint16_t found = 0;
            for (std::size_t k = 1; k < itch::MarketBooks<>::kLocates && !found; ++k)
                if (books.book(static_cast<std::uint16_t>(k)).listed && books.book(static_cast<std::uint16_t>(k)).symbol == e.stock)
                    found = static_cast<std::uint16_t>(k);
            it = locates.emplace(key, found).first;
        }
        const std::uint16_t loc = it->second;
        if (!loc || e.shares == 0) {
            ouch::Rejected j;
            j.timestamp = ts;
            j.token = e.token;
            j.reason = loc ? 'Z' : 'S';
            reply(j);
            ++rejects;
            return;
        }
        reply(ouch::Accepted::from(e, ts, order_ref++));
        const itch::Book& b = books.book(loc);
        std::uint32_t filled = 0, px = 0;
        if (e.side == 'B' && !b.asks.empty() && e.price >= b.asks.best().price) {
            px = b.asks.best().price;
            filled = static_cast<std::uint32_t>(std::min<std::uint64_t>(e.shares, b.asks.best().shares));
        } else if (e.side != 'B' && !b.bids.empty() && e.price <= b.bids.best().price) {
            px = b.bids.best().price;
            filled = static_cast<std::uint32_t>(std::min<std::uint64_t>(e.shares, b.bids.best().shares));
        }
        if (filled) {
            ouch::Executed x;
            x.timestamp = ts;
            x.token = e.token;
            x.shares = filled;
            x.price = px;
            x.liquidity = 'R';
            x.match = match++;
            reply(x);
            ++executions;
        }
        if (filled < e.shares && e.tif == ouch::kTifIoc) {
            ouch::Canceled c;
            c.timestamp = ts;
            c.token = e.token;
            c.decrement = e.shares - filled;
            c.reason = 'I';
            reply(c);
            ++ioc_cancels;
        }
    }

    void poll_orders() {
        if (!client) {
            if (listen_fd) {
                net::Fd c = net::tcp_accept(listen_fd.get());
                if (c) {
                    client = std::move(c);
                    framer = soup::Framer();
                    logged_in = false;
                }
            }
            return;
        }
        const ssize_t r = ::recv(client.get(), framer.write_ptr(), framer.write_space(), MSG_DONTWAIT);
        const std::uint64_t rx_tsc = sys::rdtsc();
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            client.reset();
            return;
        }
        if (r > 0) {
            framer.commit(static_cast<std::size_t>(r));
            net::quickack(client.get());
        }
        char t;
        const std::byte* p;
        std::size_t n;
        while (client && framer.next(t, p, n)) {
            if (t == soup::type::LoginRequest) {
                soup::Login l;
                if (!soup::Login::decode(p, n, l)) {
                    const std::byte reason[1] = {std::byte{'A'}};
                    send_soup(soup::type::LoginRejected, reason, 1);
                    client.reset();
                    break;
                }
                std::byte buf[64];
                const std::size_t k = soup::login_accepted(buf, "CPEED00001", soup_seq);
                net::send_all(client.get(), buf, k);
                logged_in = true;
            } else if (t == soup::type::UnsequencedData && logged_in) {
                ouch::EnterOrder e;
                if (ouch::EnterOrder::decode(p, n, e)) on_order(e, rx_tsc);
            } else if (t == soup::type::LogoutRequest) {
                client.reset();
            }
        }
        if (client && clock.to_ns(sys::rdtsc() - last_tx_tsc) > soup::kHeartbeatNs) send_soup(soup::type::ServerHeartbeat, nullptr, 0);
    }

    void poll_requests(const mold::Session& session) {
        std::byte buf[64];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        for (;;) {
            const ssize_t r = recvfrom(req_sock.get(), buf, sizeof buf, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &fl);
            if (r <= 0) return;
            mold::Request q;
            if (!mold::Request::decode(buf, static_cast<std::size_t>(r), q) || q.session != session) continue;
            ++requests;
            std::uint64_t s = q.seq;
            const std::uint64_t end = std::min<std::uint64_t>(q.seq + q.count, sent_through + 1);
            mold::PacketBuilder pb(session);
            while (s < end) {
                pb.begin(s);
                while (s < end && pb.add(day.msg(s), day.len(s))) ++s;
                sendto(req_sock.get(), pb.data(), pb.size(), 0, reinterpret_cast<const sockaddr*>(&from), fl);
                retransmitted += pb.count();
            }
        }
    }

    std::uint64_t sent_through = 0;  // highest sequence number published
};

}  // namespace

int main(int argc, char** argv) {
    Venue v;
    v.o = parse(argc, argv);
    const Options& o = v.o;
    if (o.core >= 0) sys::pin_thread(o.core);

    std::vector<std::byte> synthetic;
    if (o.synthetic) {
        itch::SyntheticConfig cfg;
        cfg.messages = o.synthetic;
        cfg.symbols = o.symbols;
        synthetic = itch::SyntheticDay(cfg).generate();
        v.day.data = synthetic.data();
        v.day.size = synthetic.size();
    } else {
        const int fd = ::open(o.itch_file.c_str(), O_RDONLY);
        struct stat st{};
        if (fd < 0 || fstat(fd, &st) != 0) {
            std::perror(o.itch_file.c_str());
            return 1;
        }
        void* p = mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
        if (p == MAP_FAILED) {
            std::perror("mmap");
            return 1;
        }
        v.day.data = static_cast<const std::byte*>(p);
        v.day.size = static_cast<std::size_t>(st.st_size);
    }
    {
        itch::FrameCursor cur(v.day.data, v.day.size);
        const std::byte* m;
        std::size_t len;
        while (v.day.offset.size() < o.max_messages && cur.next(m, len))
            v.day.offset.push_back(static_cast<std::uint64_t>(m - v.day.data - 2));
    }
    v.sent_tsc.assign(v.day.count(), 0);

    net::UdpOptions uo;
    uo.interface = o.interface;
    v.tx = net::udp_sender(uo);
    std::string err;
    v.req_sock = net::udp_receiver(o.rerequest, uo, &err);
    v.listen_fd = net::tcp_listen(o.orders);
    if (!v.tx || !v.req_sock || !v.listen_fd) {
        std::fprintf(stderr, "socket setup failed: %s\n", err.c_str());
        return 1;
    }
    const mold::Session session = mold::make_session("CPEED00001");
    std::fprintf(stderr, "venue: %zu messages, lines %s / %s, re-request %s, orders %s\n", v.day.count(), o.line_a.str().c_str(),
                 o.line_b.str().c_str(), o.rerequest.str().c_str(), o.orders.str().c_str());

    if (o.wait_for_client) {
        while (!v.logged_in) {
            v.poll_orders();
            usleep(1000);
        }
        std::fprintf(stderr, "venue: client logged in, publishing at %.0f msgs/s\n", o.rate);
    }

    std::bernoulli_distribution drop_a(o.loss_a), drop_b(o.loss_b);
    mold::PacketBuilder pb(session, 1400);
    const double ticks_per_msg = v.clock.ticks_per_ns() * 1e9 / o.rate;
    double next_send = static_cast<double>(sys::rdtsc());
    std::uint64_t seq = 1;
    const std::uint64_t n = v.day.count();
    std::uint64_t last_heartbeat = sys::rdtsc();
    while (seq <= n) {
        const std::uint64_t now = sys::rdtsc();
        if (static_cast<double>(now) >= next_send) {
            pb.begin(seq);
            const std::uint64_t first = seq;
            while (seq <= n && seq - first < o.packet_messages && pb.add(v.day.msg(seq), v.day.len(seq))) ++seq;
            const bool da = drop_a(v.rng), db = drop_b(v.rng);
            const std::uint64_t t = sys::rdtsc();
            if (!da) v.send_line(pb.data(), pb.size(), o.line_a), ++v.sent_a;
            else ++v.dropped_a;
            if (!db) v.send_line(pb.data(), pb.size(), o.line_b), ++v.sent_b;
            else ++v.dropped_b;
            ++v.packets;
            for (std::uint64_t s = first; s < seq; ++s) {
                v.sent_tsc[s - 1] = t;
                itch::dispatch(v.day.msg(s), v.day.len(s), v.books);
            }
            v.sent_through = seq - 1;
            next_send += static_cast<double>(seq - first) * ticks_per_msg;
            if (static_cast<double>(now) - next_send > 1e9) next_send = static_cast<double>(now);  // do not burst after a stall
            last_heartbeat = t;
        }
        v.poll_requests(session);
        v.poll_orders();
        (void)last_heartbeat;
    }
    // End of session, then keep serving re-requests and orders for a while.
    const std::uint64_t end_tsc = sys::rdtsc();
    std::uint64_t last_eos = 0;
    while (v.clock.to_ns(sys::rdtsc() - end_tsc) < static_cast<std::uint64_t>(o.linger_s * 1e9)) {
        if (v.clock.to_ns(sys::rdtsc() - last_eos) > 100'000'000) {
            pb.end_of_session(n + 1);
            v.send_line(pb.data(), pb.size(), o.line_a);
            v.send_line(pb.data(), pb.size(), o.line_b);
            last_eos = sys::rdtsc();
        }
        v.poll_requests(session);
        v.poll_orders();
        usleep(50);
    }

    const double tpn = v.clock.ticks_per_ns();
    std::printf("venue: published %llu messages in %llu packets; line A sent %llu (dropped %llu), line B sent %llu (dropped %llu)\n",
                static_cast<unsigned long long>(n), static_cast<unsigned long long>(v.packets),
                static_cast<unsigned long long>(v.sent_a), static_cast<unsigned long long>(v.dropped_a),
                static_cast<unsigned long long>(v.sent_b), static_cast<unsigned long long>(v.dropped_b));
    std::printf("venue: %llu retransmission requests, %llu messages retransmitted\n", static_cast<unsigned long long>(v.requests),
                static_cast<unsigned long long>(v.retransmitted));
    std::printf("venue: %llu orders, %llu executions, %llu IOC cancels, %llu rejects, %llu without a valid trigger\n",
                static_cast<unsigned long long>(v.orders), static_cast<unsigned long long>(v.executions),
                static_cast<unsigned long long>(v.ioc_cancels), static_cast<unsigned long long>(v.rejects),
                static_cast<unsigned long long>(v.bad_tokens));
    if (v.t2t.count())
        std::printf("tick-to-trade, wire to wire on this host (ITCH packet sent -> OUCH order received), us: %s\n",
                    v.t2t.summary(tpn * 1000.0, "us", 1).c_str());
    return 0;
}

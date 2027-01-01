// cpeed_venue: a NASDAQ-style venue on one machine, for end-to-end and tick-to-trade
// tests. Publishes ITCH 5.0 as MoldUDP64 on two multicast lines (A/B, with optional
// injected loss), answers retransmission requests, and accepts OUCH 4.2 orders over
// SoupBinTCP. Two ways to run it:
//
//   replay (--itch FILE, --synthetic N)  publishes a recorded or synthetic day and fills
//       IOC orders against the best level of the book it publishes (no queue, no resting);
//   exchange (--exchange N)  runs exchange::MatchingEngine: N commands of synthetic order
//       flow (limit, market, IOC, cancel, replace) on --symbols books, generated as the
//       feed goes out, and the client's OUCH orders enter the same engine: they trade by
//       price-time priority, rest (day orders), can be cancelled, and appear on the feed
//       like everyone else's. What is published is the engine's own ITCH output; at the
//       end, the books rebuilt from it are compared with the engine's.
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
#include <memory>
#include <cstring>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>
#include "cpeed/exchange/itch_out.hpp"
#include "cpeed/exchange/matching_engine.hpp"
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
    std::size_t exchange = 0;  // commands of synthetic order flow through the matching engine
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
        "usage: cpeed_venue (--itch FILE | --synthetic N | --exchange N) [options]\n"
        "  --exchange N         run the matching engine: N commands of synthetic order flow, client\n"
        "                       orders matched with it (default books: 8 symbols, X0..X7)\n"
        "  --symbols N          symbols in the synthetic day or books in the exchange (default 200 / 8)\n"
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
    bool symbols_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto v = [&]() -> std::string {
            if (i + 1 >= argc) usage();
            return argv[++i];
        };
        if (a == "--itch") o.itch_file = v();
        else if (a == "--synthetic") o.synthetic = std::stoull(v());
        else if (a == "--exchange") o.exchange = std::stoull(v());
        else if (a == "--symbols") o.symbols = static_cast<std::uint16_t>(std::stoul(v())), symbols_set = true;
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
    if (o.itch_file.empty() && !o.synthetic && !o.exchange) usage();
    if (o.exchange && !symbols_set) o.symbols = 8;
    if (o.exchange && (o.symbols == 0 || o.symbols > 4096)) usage();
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

struct Venue;

// The engine's ITCH goes to the feed; fills involving the client's orders also become
// OUCH executions (held until the command that caused them has been acknowledged).
struct ExchangeSink : exchange::ItchOut {
    Venue* venue = nullptr;
    void on_trade(const exchange::Trade& t);
};

constexpr std::uint32_t kClient = 1;  // owner of the client's orders; the synthetic flow is 0

// The synthetic order flow: limit orders around a wandering mid (1 in 8 marketable, 1 in
// 10 IOC), market orders, cancels and replaces of resting orders. Prices $10.00-$91.91 in
// cents, as ITCH prices (4 decimals).
struct Flow {
    static constexpr exchange::InstrumentSpec kSpec{100'000, 100, 8192};
    std::mt19937_64 rng{7};
    std::vector<int> mid;                   // levels
    std::vector<exchange::OrderId> resting;  // may include orders already gone
    static exchange::Price px(int level) { return kSpec.min_price + static_cast<exchange::Price>(level) * kSpec.tick; }
};

struct Venue {
    Options o;
    Day day;
    // exchange mode
    std::unique_ptr<exchange::MatchingEngine<ExchangeSink>> engine;
    Flow flow;
    std::size_t commands = 0, parsed = 0;
    std::vector<ouch::Token> tokens;                     // client order -> its token (user_ref indexes this)
    std::unordered_map<std::string, exchange::OrderId> by_token;  // resting client orders
    std::vector<ouch::Executed> pending;                 // client executions from the current command
    std::uint64_t client_fills = 0, client_rested = 0, client_cancels = 0, after_close = 0;
    bool closed = false;  // the session has ended: no more matching (end of session follows)
    std::uint64_t open_ns = 0, open_tsc = 0;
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

    // ---- exchange mode ---------------------------------------------------------------

    std::uint64_t itch_time() const { return open_ns + clock.to_ns(sys::rdtsc() - open_tsc); }  // ns since midnight

    // New engine output becomes sequenced feed messages.
    void sync_day() {
        const auto& out = engine->sink().out;
        itch::FrameCursor cur(out.data() + parsed, out.size() - parsed);
        const std::byte* m;
        std::size_t len;
        while (cur.next(m, len)) day.offset.push_back(static_cast<std::uint64_t>(m - out.data() - 2));
        parsed += cur.consumed();
        day.data = out.data();
        day.size = out.size();
        sent_tsc.resize(day.count(), 0);
    }

    // One command of synthetic flow (warm-up: passive orders only).
    void flow_step(bool warm) {
        auto& e = *engine;
        auto& f = flow;
        e.sink().timestamp = warm ? open_ns - 60'000'000'000 : itch_time();  // warm-up: the minute before the open
        const auto ins = static_cast<exchange::Instrument>(f.rng() % e.instruments());
        int& mid = f.mid[ins];
        if (!warm && f.rng() % 64 == 0) mid = std::clamp(mid + (f.rng() % 2 ? 1 : -1), 256, 8192 - 256);
        const unsigned a = warm ? 0 : static_cast<unsigned>(f.rng() % 100);
        const auto side = f.rng() & 1 ? exchange::Side::Sell : exchange::Side::Buy;
        if (a < 55) {
            const bool marketable = !warm && f.rng() % 8 == 0;
            const int off = static_cast<int>(1 + f.rng() % 32);
            const int lvl = side == exchange::Side::Buy ? (marketable ? mid + off / 4 : mid - off) : (marketable ? mid - off / 4 : mid + off);
            const auto tif = !warm && f.rng() % 10 == 0 ? exchange::Tif::Ioc : exchange::Tif::Day;
            const auto r = e.submit({ins, side, exchange::Kind::Limit, tif, Flow::px(lvl), static_cast<exchange::Qty>(100 * (1 + f.rng() % 10))});
            if (r.rested) f.resting.push_back(r.id);
        } else if (a < 60) {
            e.submit({ins, side, exchange::Kind::Market, exchange::Tif::Ioc, 0, static_cast<exchange::Qty>(100 * (1 + f.rng() % 5))});
        } else if (!f.resting.empty()) {
            std::size_t k = f.rng() % f.resting.size();
            while (!e.live(f.resting[k]) && f.resting.size() > 1) {  // drop orders that are gone
                f.resting[k] = f.resting.back();
                f.resting.pop_back();
                k = f.rng() % f.resting.size();
            }
            if (a < 88) e.cancel(f.resting[k]);
            else {
                const int off = static_cast<int>(1 + f.rng() % 32);
                const auto r = e.replace(f.resting[k], Flow::px(mid + (f.rng() & 1 ? off : -off)), static_cast<exchange::Qty>(100 * (1 + f.rng() % 10)));
                if (r.reject == exchange::Reject::None) f.resting[k] = r.id;
            }
        }
        ++commands;
        send_pending();
    }

    // Keeps at least `ahead` messages ready past `seq`, until the flow is done.
    void top_up(std::uint64_t seq, std::uint64_t ahead) {
        while (commands < o.exchange && day.count() < seq + ahead) {
            flow_step(false);
            sync_day();
        }
    }

    void send_pending() {
        for (const auto& x : pending) reply(x);
        executions += pending.size();
        pending.clear();
    }

    void client_fill(const exchange::Trade& t) {
        for (int k = 0; k < 2; ++k) {
            const bool maker = k == 0;
            if ((maker ? t.maker_owner : t.taker_owner) != kClient) continue;
            ouch::Executed x;
            x.timestamp = engine->sink().timestamp;
            x.token = tokens[maker ? t.maker_user_ref : t.taker_user_ref];
            x.shares = t.qty;
            x.price = t.price;
            x.liquidity = maker ? 'A' : 'R';  // added liquidity (resting) or removed it
            x.match = t.match;
            pending.push_back(x);
            ++client_fills;
            if (maker && t.maker_leaves == 0) by_token.erase(std::string(x.token.data(), x.token.size()));
        }
    }

    void on_exchange_order(const ouch::EnterOrder& e, std::uint64_t ts) {
        std::uint64_t key;
        std::memcpy(&key, e.stock.data(), 8);
        const auto it = locates.find(key);
        auto reject = [&](char why) {
            ouch::Rejected j;
            j.timestamp = ts;
            j.token = e.token;
            j.reason = why;
            reply(j);
            ++rejects;
        };
        if (closed) {  // an order still in flight when the session ended
            ++after_close;
            return reject('C');  // exchange closed
        }
        if (it == locates.end()) return reject('S');  // unknown stock
        if (e.shares == 0) return reject('Z');
        tokens.push_back(e.token);
        exchange::NewOrder o{static_cast<exchange::Instrument>(it->second - 1),
                             e.side == 'B' ? exchange::Side::Buy : exchange::Side::Sell,
                             exchange::Kind::Limit,
                             e.tif == ouch::kTifIoc ? exchange::Tif::Ioc : exchange::Tif::Day,
                             e.price, e.shares, kClient, tokens.size() - 1};
        engine->sink().timestamp = itch_time();
        const exchange::Result r = engine->submit(o);
        if (r.reject != exchange::Reject::None) {
            pending.clear();
            tokens.pop_back();
            return reject(r.reject == exchange::Reject::BadPrice ? 'X' : 'O');
        }
        reply(ouch::Accepted::from(e, ts, r.id));
        send_pending();
        if (r.expired) {
            ouch::Canceled c;
            c.timestamp = ts;
            c.token = e.token;
            c.decrement = r.expired;
            c.reason = 'I';
            reply(c);
            ++ioc_cancels;
        }
        if (r.rested) {
            by_token[std::string(e.token.data(), e.token.size())] = r.id;
            ++client_rested;
        }
        sync_day();
    }

    void on_exchange_cancel(const ouch::CancelOrder& c) {
        const auto it = by_token.find(std::string(c.token.data(), c.token.size()));
        if (closed || it == by_token.end()) return;  // unknown, already done, or after the close: no response
        const exchange::Qty open = engine->open_qty(it->second);
        if (c.shares >= open) return;      // nothing to take off
        engine->sink().timestamp = itch_time();
        const exchange::Qty gone = engine->cancel(it->second, c.shares == 0 ? 0 : open - c.shares);
        ouch::Canceled x;
        x.timestamp = engine->sink().timestamp;
        x.token = c.token;
        x.decrement = gone;
        x.reason = 'U';
        reply(x);
        ++client_cancels;
        if (!engine->live(it->second)) by_token.erase(it);
        sync_day();
    }

    // The books rebuilt from what was published equal the engine's, level by level.
    bool published_books_match() const {
        for (std::size_t k = 0; k < engine->instruments(); ++k) {
            const auto i = static_cast<exchange::Instrument>(k);
            const itch::Book& b = books.book(static_cast<std::uint16_t>(k + 1));
            for (const auto s : {exchange::Side::Buy, exchange::Side::Sell}) {
                std::vector<std::tuple<std::uint32_t, std::uint64_t, std::uint32_t>> want, got;
                engine->for_each_level(i, s, [&](exchange::Price p, std::uint64_t q, std::uint32_t n) { want.emplace_back(p, q, n); });
                auto read = [&](const auto& ladder) {
                    for (std::size_t k = 0; k < ladder.depth(); ++k) got.emplace_back(ladder.level(k).price, ladder.level(k).shares, ladder.level(k).orders);
                };
                if (s == exchange::Side::Buy) read(b.bids);
                else read(b.asks);
                if (want != got) return false;
            }
        }
        return books.stats().unknown_ref == 0 && books.stats().missing_level == 0;
    }

    // Publishes everything not yet sent, in full packets (after the paced run: client
    // orders during the linger also reach the feed).
    void publish_new(mold::PacketBuilder& pb) {
        while (sent_through < day.count()) {
            const std::uint64_t s0 = sent_through + 1;
            pb.begin(s0);
            std::uint64_t s = s0;
            while (s <= day.count() && pb.add(day.msg(s), day.len(s))) ++s;
            send_line(pb.data(), pb.size(), o.line_a);
            send_line(pb.data(), pb.size(), o.line_b);
            const std::uint64_t t = sys::rdtsc();
            for (std::uint64_t q = s0; q < s; ++q) {
                sent_tsc[q - 1] = t;
                itch::dispatch(day.msg(q), day.len(q), books);
            }
            sent_through = s - 1;
        }
    }

    // ---- both modes -------------------------------------------------------------------

    void on_order(const ouch::EnterOrder& e, std::uint64_t rx_tsc) {
        ++orders;
        const std::uint64_t trigger = token_seq(e.token);
        if (trigger && trigger <= sent_tsc.size() && sent_tsc[trigger - 1]) t2t.record(rx_tsc - sent_tsc[trigger - 1]);
        else ++bad_tokens;
        const std::uint64_t ts = clock.to_ns(sys::rdtsc());
        if (engine) return on_exchange_order(e, ts);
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
                ouch::CancelOrder c;
                if (ouch::EnterOrder::decode(p, n, e)) on_order(e, rx_tsc);
                else if (engine && ouch::CancelOrder::decode(p, n, c)) on_exchange_cancel(c);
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

void ExchangeSink::on_trade(const exchange::Trade& t) {
    ItchOut::on_trade(t);
    if (t.maker_owner == kClient || t.taker_owner == kClient) venue->client_fill(t);
}

}  // namespace

int main(int argc, char** argv) {
    Venue v;
    v.o = parse(argc, argv);
    const Options& o = v.o;
    if (o.core >= 0) sys::pin_thread(o.core);

    std::vector<std::byte> synthetic;
    if (o.exchange) {
        v.engine = std::make_unique<exchange::MatchingEngine<ExchangeSink>>(
            std::vector<exchange::InstrumentSpec>(o.symbols, Flow::kSpec), std::size_t{1} << 20);
        auto& sink = v.engine->sink();
        sink.venue = &v;
        sink.out.reserve(std::size_t{48} * (o.exchange + 1000 * o.symbols) + (std::size_t{16} << 20));
        v.open_ns = 34'200'000'000'000;  // the feed's clock starts at 9:30:00
        v.open_tsc = sys::rdtsc();
        sink.timestamp = v.open_ns;
        sink.start(o.symbols);
        for (std::uint16_t i = 0; i < o.symbols; ++i) {
            std::uint64_t key;
            const auto sym = itch::make_symbol("X" + std::to_string(i));
            std::memcpy(&key, sym.data(), 8);
            v.locates.emplace(key, static_cast<std::uint16_t>(i + 1));
        }
        v.flow.mid.assign(o.symbols, 4096);
        for (std::size_t k = 0; k < 400u * o.symbols; ++k) v.flow_step(true);  // books before the open
        v.commands = 0;
        v.sync_day();
    } else if (o.synthetic) {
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
    if (!o.exchange) {
        itch::FrameCursor cur(v.day.data, v.day.size);
        const std::byte* m;
        std::size_t len;
        while (v.day.offset.size() < o.max_messages && cur.next(m, len))
            v.day.offset.push_back(static_cast<std::uint64_t>(m - v.day.data - 2));
        v.sent_tsc.assign(v.day.count(), 0);
    }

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
    if (o.exchange)
        std::fprintf(stderr, "venue: matching engine, %u books (X0..X%u), %zu commands of order flow; lines %s / %s, re-request %s, orders %s\n",
                     unsigned(o.symbols), unsigned(o.symbols - 1), o.exchange, o.line_a.str().c_str(), o.line_b.str().c_str(),
                     o.rerequest.str().c_str(), o.orders.str().c_str());
    else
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
    std::uint64_t n = v.day.count();
    std::uint64_t last_heartbeat = sys::rdtsc();
    if (o.exchange) v.open_tsc = sys::rdtsc();  // 9:30:00 is now
    for (;;) {
        if (o.exchange) {
            v.top_up(seq, 4u * o.packet_messages);
            n = v.day.count();
        }
        if (seq > n) break;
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
    // End of session, then keep serving re-requests and orders for a while. The exchange
    // closes first: an order that trades after the end of session was announced would
    // publish messages past it, which a client that has already left never sees.
    if (o.exchange) {
        v.closed = true;
        v.publish_new(pb);
        n = v.day.count();
    }
    const std::uint64_t end_tsc = sys::rdtsc();
    std::uint64_t last_eos = 0;
    while (v.clock.to_ns(sys::rdtsc() - end_tsc) < static_cast<std::uint64_t>(o.linger_s * 1e9)) {
        if (o.exchange) {
            v.publish_new(pb);
            n = v.day.count();
        }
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

    if (o.exchange) {  // anything that came in during the last poll
        v.publish_new(pb);
        n = v.day.count();
        pb.end_of_session(n + 1);
        v.send_line(pb.data(), pb.size(), o.line_a);
        v.send_line(pb.data(), pb.size(), o.line_b);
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
    if (o.exchange) {
        const bool same = v.published_books_match();
        std::printf("venue: exchange: %zu commands of order flow, %llu trades (%llu executions for the client), %zu orders resting; "
                    "client orders: %llu rested, %llu cancelled, %llu after the close; books rebuilt from the feed match the engine: %s\n",
                    v.commands, static_cast<unsigned long long>(v.engine->matches()), static_cast<unsigned long long>(v.client_fills),
                    v.engine->resting(), static_cast<unsigned long long>(v.client_rested),
                    static_cast<unsigned long long>(v.client_cancels), static_cast<unsigned long long>(v.after_close),
                    same ? "yes" : "NO");
        if (!same) return 1;
    }
    if (v.t2t.count())
        std::printf("tick-to-trade, wire to wire on this host (ITCH packet sent -> OUCH order received), us: %s\n",
                    v.t2t.summary(tpn * 1000.0, "us", 1).c_str());
    return 0;
}

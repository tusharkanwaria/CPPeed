// cpeed_t2t: the trading side of a tick-to-trade loop. Receives ITCH over MoldUDP64 on
// two multicast lines (A/B arbitration, gap re-requests), maintains full-market L3
// books, and when a simple taker rule fires sends an OUCH 4.2 IOC order over SoupBinTCP.
// Optionally publishes every book update to shared memory for other processes, and
// logs orders through the asynchronous logger.
//
// Receive modes (compare them with the wake-up and tick-to-trade tables):
//   spin   non-blocking recvmmsg on every socket in a tight loop (one core at 100%)
//   epoll  sleep in epoll_wait until a socket is readable (no CPU when idle)
//   uring  receives kept in flight in io_uring; completions reaped from shared memory
//
// Latencies reported (software timestamps; NIC hardware timestamps where available):
//   wake-up         kernel receive timestamp -> packet in user space
//   tick-to-trade   kernel receive timestamp of the triggering packet -> order send()
//   in process      packet in user space -> order send() (parse, book, decision, encode)
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include "cpeed/ipc/market_data.hpp"
#include "cpeed/ipc/shm.hpp"
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/log/async_logger.hpp"
#include "cpeed/metrics.hpp"
#include "cpeed/mold/moldudp64.hpp"
#include "cpeed/net/epoll.hpp"
#include "cpeed/net/tcp.hpp"
#include "cpeed/net/udp.hpp"
#include "cpeed/net/uring.hpp"
#include "cpeed/ouch/ouch42.hpp"
#include "cpeed/ouch/soupbintcp.hpp"
#include "cpeed/sys/cpu.hpp"
#include "cpeed/sys/memory.hpp"
#include "cpeed/sys/tsc.hpp"

using namespace cpeed;

namespace {

enum class Mode { Spin, Epoll, Uring };

struct Options {
    net::Endpoint line_a = net::Endpoint::parse("239.100.1.1:31001");
    net::Endpoint line_b = net::Endpoint::parse("239.100.1.2:31002");
    net::Endpoint rerequest = net::Endpoint::parse("127.0.0.1:31010");
    net::Endpoint orders = net::Endpoint::parse("127.0.0.1:31020");
    std::string interface = "127.0.0.1";
    Mode mode = Mode::Spin;
    int core = -1;
    int busy_poll_us = 0;
    bool lock = false;
    double seconds = 600;
    // Strategy: IOC buy at the ask when the spread is at most `max_spread` and the ask
    // shows at least `min_ask` shares, at most one order per `interval_us`.
    std::uint32_t max_spread = 200;  // $0.02
    std::uint64_t min_ask = 100;
    std::uint32_t shares = 100;
    double interval_us = 500;
    std::uint64_t max_orders = 100'000;
    std::string shm;
    std::string log_file;
};

[[noreturn]] void usage() {
    std::fputs(
        "usage: cpeed_t2t [options]\n"
        "  --mode spin|epoll|uring  receive loop (default spin)\n"
        "  --line-a, --line-b ADDR:PORT  multicast lines (defaults match cpeed_venue)\n"
        "  --rerequest ADDR:PORT    retransmission server; --orders ADDR:PORT  OUCH port\n"
        "  --interface ADDR         multicast interface (default 127.0.0.1)\n"
        "  --core N                 pin to core N; --busy-poll US  SO_BUSY_POLL; --lock  mlockall\n"
        "  --max-spread P           strategy: max spread in price units (default 200 = $0.02)\n"
        "  --min-ask N              strategy: min shares at the ask (default 100)\n"
        "  --shares N               order size (default 100)\n"
        "  --interval-us US         at most one order per US microseconds (default 500)\n"
        "  --max-orders N           stop sending after N orders (default 100000)\n"
        "  --shm NAME               publish book updates to shared memory (e.g. /cpeed_md)\n"
        "  --log FILE               log orders and executions through the async logger\n"
        "  --seconds S              give up after S seconds (default 600)\n",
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
        if (a == "--mode") {
            const std::string m = v();
            o.mode = m == "epoll" ? Mode::Epoll : m == "uring" ? Mode::Uring : m == "spin" ? Mode::Spin : (usage(), Mode::Spin);
        } else if (a == "--line-a") o.line_a = net::Endpoint::parse(v());
        else if (a == "--line-b") o.line_b = net::Endpoint::parse(v());
        else if (a == "--rerequest") o.rerequest = net::Endpoint::parse(v());
        else if (a == "--orders") o.orders = net::Endpoint::parse(v());
        else if (a == "--interface") o.interface = v();
        else if (a == "--core") o.core = std::stoi(v());
        else if (a == "--busy-poll") o.busy_poll_us = std::stoi(v());
        else if (a == "--lock") o.lock = true;
        else if (a == "--max-spread") o.max_spread = static_cast<std::uint32_t>(std::stoul(v()));
        else if (a == "--min-ask") o.min_ask = std::stoull(v());
        else if (a == "--shares") o.shares = static_cast<std::uint32_t>(std::stoul(v()));
        else if (a == "--interval-us") o.interval_us = std::stod(v());
        else if (a == "--max-orders") o.max_orders = std::stoull(v());
        else if (a == "--shm") o.shm = v();
        else if (a == "--log") o.log_file = v();
        else if (a == "--seconds") o.seconds = std::stod(v());
        else usage();
    }
    return o;
}

const char* mode_name(Mode m) { return m == Mode::Spin ? "spin" : m == Mode::Epoll ? "epoll" : "uring"; }

class Client;

struct Hook {
    Client* c;
    void on_top(std::uint16_t loc, const itch::Book& b, std::uint64_t ts);
    void on_trade(std::uint16_t loc, const itch::Book& b, std::uint32_t px, std::uint64_t shares, char side, std::uint64_t ts);
};

class Client {
public:
    explicit Client(const Options& o) : o_(o), books_(1u << 22, sys::PageMode::Auto, Hook{this}) {
        interval_ticks_ = static_cast<std::uint64_t>(o.interval_us * 1000.0 * clock_.ticks_per_ns());
    }

    bool setup() {
        net::UdpOptions uo;
        uo.interface = o_.interface;
        uo.busy_poll_us = o_.busy_poll_us;
        std::string err;
        a_ = net::udp_receiver(o_.line_a, uo, &err);
        b_ = net::udp_receiver(o_.line_b, uo, &err);
        req_ = net::udp_receiver(net::Endpoint::parse("127.0.0.1:0"), uo, &err);
        if (!a_ || !b_ || !req_) {
            std::fprintf(stderr, "udp setup failed: %s\n", err.c_str());
            return false;
        }
        tcp_ = net::tcp_connect(o_.orders, 100, o_.busy_poll_us);
        if (!tcp_) {
            std::fprintf(stderr, "cannot connect to %s\n", o_.orders.str().c_str());
            return false;
        }
        std::byte buf[64];
        net::send_all(tcp_.get(), buf, soup::login_request(buf, "CPEED", "secret", "", 1));
        last_tx_ = sys::rdtsc();
        if (!o_.shm.empty()) {
            shm_ = ipc::Shared<ipc::MarketShm>::create(o_.shm);
            if (!shm_) {
                std::fprintf(stderr, "cannot create shared memory %s\n", o_.shm.c_str());
                return false;
            }
        }
        if (!o_.log_file.empty()) {
            log_file_ = std::fopen(o_.log_file.c_str(), "w");
            if (log_file_) logger_ = std::make_unique<log::AsyncLogger>(log_file_);
        }
        if (o_.mode == Mode::Uring) {
            uring_ = std::make_unique<net::UringUdpReceiver>(64);
            if (!uring_->ok() || !uring_->add_socket(a_.get()) || !uring_->add_socket(b_.get()) || !uring_->add_socket(req_.get())) {
                std::fputs("io_uring unavailable\n", stderr);
                return false;
            }
        } else if (o_.mode == Mode::Epoll) {
            for (int fd : {a_.get(), b_.get(), req_.get()}) loop_.add(fd, &Client::on_readable, this);
            loop_.add(tcp_.get(), &Client::on_tcp_readable, this);
        }
        return true;
    }

    int run() {
        const std::uint64_t start = sys::rdtsc();
        const auto limit = static_cast<std::uint64_t>(o_.seconds * 1e9);
        std::uint64_t ended_at = 0, iter = 0;
        while (true) {
            switch (o_.mode) {
                case Mode::Spin:
                    for (int fd : {a_.get(), b_.get(), req_.get()}) receive(fd);
                    break;
                case Mode::Epoll:
                    loop_.run_once(1);
                    break;
                case Mode::Uring:
                    uring_->poll([&](const net::UringUdpReceiver::Packet& p) {
                        ++line_packets_[std::min(p.socket, 2)];
                        on_datagram(p.data, p.size, p.kernel_ns);
                    });
                    break;
            }
            if ((++iter & 63) == 0 || order_sent_) {
                order_sent_ = false;
                if (o_.mode != Mode::Epoll) poll_tcp();
                housekeeping();
                const std::uint64_t now = sys::rdtsc();
                if (clock_.to_ns(now - start) > limit) {
                    std::fputs("timeout\n", stderr);
                    break;
                }
                if (rx_.ended() && !ended_at) ended_at = now;
                // After the end of session, wait briefly for the last order replies.
                if (ended_at && (inflight_ == 0 || clock_.to_ns(now - ended_at) > 500'000'000)) break;
            }
        }
        return report();
    }

    // --- book listener (called from inside the ITCH dispatch) ---
    void on_top(std::uint16_t loc, const itch::Book& b, std::uint64_t ts) {
        if (shm_) {
            ipc::TopOfBook t{ts, b.bids.empty() ? 0 : b.bids.best().price, b.asks.empty() ? 0 : b.asks.best().price,
                             b.bids.empty() ? 0 : b.bids.best().shares, b.asks.empty() ? 0 : b.asks.best().shares};
            shm_->tops[loc].store(t);
            shm_->updates.publish({sys::rdtsc(), seq_, loc, 'T', ' ', 0, 0, t});
            ++shm_published_;
        }
        if (b.bids.empty() || b.asks.empty() || orders_ >= o_.max_orders || !logged_in_) return;
        const auto& ask = b.asks.best();
        if (ask.price - b.bids.best().price > o_.max_spread || ask.shares < o_.min_ask) return;
        const std::uint64_t now = sys::rdtsc();
        if (now - last_order_ < interval_ticks_ || inflight_ >= kMaxInflight) return;
        last_order_ = now;
        send_order(loc, b, ask.price);
    }

    void on_trade(std::uint16_t loc, const itch::Book& b, std::uint32_t px, std::uint64_t shares, char side, std::uint64_t ts) {
        if (!shm_) return;
        ipc::TopOfBook t{ts, b.bids.empty() ? 0 : b.bids.best().price, b.asks.empty() ? 0 : b.asks.best().price,
                         b.bids.empty() ? 0 : b.bids.best().shares, b.asks.empty() ? 0 : b.asks.best().shares};
        shm_->updates.publish({sys::rdtsc(), seq_, loc, 'X', side, px, shares, t});
        ++shm_published_;
    }

private:
    static constexpr std::uint64_t kMaxInflight = 64;

    static void on_readable(void* self, int fd, std::uint32_t) { static_cast<Client*>(self)->receive(fd); }
    static void on_tcp_readable(void* self, int, std::uint32_t) { static_cast<Client*>(self)->poll_tcp(); }

    void receive(int fd) {
        const int n = batch_.receive(fd);
        for (int i = 0; i < n; ++i) {
            if (fd == a_.get()) ++line_packets_[0];
            else if (fd == b_.get()) ++line_packets_[1];
            else ++line_packets_[2];
            on_datagram(batch_.data(i), batch_.size(i), batch_.kernel_ns(i));
        }
    }

    void on_datagram(const std::byte* p, std::size_t n, std::uint64_t kernel_ns) {
        rx_tsc_ = sys::rdtsc();
        rx_kernel_ns_ = kernel_ns;
        if (kernel_ns) {
            const std::uint64_t now = net::realtime_ns();
            if (now > kernel_ns) wakeup_.record(now - kernel_ns);
        }
        const std::size_t got = rx_.on_packet(p, n, clock_.to_ns(rx_tsc_), [this](const std::byte* m, std::size_t len, std::uint64_t seq) {
            seq_ = seq;
            if (itch::dispatch(m, len, books_) != itch::Result::Ok) ++bad_messages_;
        });
        messages_ += got;
        if (got) packet_.record(sys::rdtsc() - rx_tsc_);
    }

    // The order goes out from a pre-built frame for this symbol (OUCH Enter Order inside
    // SoupBinTCP, every fixed field already encoded): only token, shares and price are
    // written per order.
    void send_order(std::uint16_t loc, const itch::Book& b, std::uint32_t price) {
        auto& tpl = templates_[loc];
        if (!tpl) [[unlikely]] {
            ouch::EnterOrder e;
            e.side = 'B';
            e.stock = b.symbol;
            e.tif = ouch::kTifIoc;
            e.firm = ouch::text<4>("CPED");
            tpl.emplace(e);
        }
        const std::byte* pkt = tpl->fill(seq_, o_.shares, price);
        const std::uint64_t rt = rx_kernel_ns_ ? net::realtime_ns() : 0;
        const std::uint64_t t = sys::rdtsc();
        if (!net::send_all(tcp_.get(), pkt, ouch::EnterOrderTemplate::kSize)) {
            tcp_.reset();
            return;
        }
        last_tx_ = t;
        in_process_.record(t - rx_tsc_);
        if (rt && rt > rx_kernel_ns_) t2t_.record(rt - rx_kernel_ns_);
        pending_[orders_ % kMaxInflight] = {seq_, t};
        ++orders_;
        ++inflight_;
        order_sent_ = true;
        if (logger_) CPEED_LOG(*logger_, "order %llu: buy %u %s @ %u, trigger seq %llu", static_cast<unsigned long long>(orders_),
                               o_.shares, log::Str(itch::trim(b.symbol)), price, static_cast<unsigned long long>(seq_));
    }

    void poll_tcp() {
        if (!tcp_) return;
        for (;;) {
            const ssize_t r = ::recv(tcp_.get(), framer_.write_ptr(), framer_.write_space(), MSG_DONTWAIT);
            if (r <= 0) {
                if (r == 0) tcp_.reset();
                break;
            }
            framer_.commit(static_cast<std::size_t>(r));
        }
        char t;
        const std::byte* p;
        std::size_t n;
        while (framer_.next(t, p, n)) {
            if (t == soup::type::LoginAccepted) {
                logged_in_ = true;
            } else if (t == soup::type::SequencedData && n > 0) {
                const std::uint64_t now = sys::rdtsc();
                switch (static_cast<char>(p[0])) {
                    case ouch::Accepted::kType:
                    case ouch::Rejected::kType: {
                        if (static_cast<char>(p[0]) == ouch::Rejected::kType) ++rejected_;
                        else ++accepted_;
                        const Pending& q = pending_[answered_ % kMaxInflight];
                        round_trip_.record(now - q.sent_tsc);
                        ++answered_;
                        --inflight_;
                        break;
                    }
                    case ouch::Executed::kType: {
                        ouch::Executed x;
                        if (ouch::Executed::decode(p, n, x)) {
                            ++executed_;
                            filled_shares_ += x.shares;
                            if (logger_) CPEED_LOG(*logger_, "executed %u @ %u", x.shares, x.price);
                        }
                        break;
                    }
                    case ouch::Canceled::kType: ++canceled_; break;
                    default: break;
                }
            }
        }
    }

    void housekeeping() {
        mold::Request r;
        if (rx_.request_due(clock_.to_ns(sys::rdtsc()), r)) {
            std::byte buf[mold::kHeader];
            r.encode(buf);
            const sockaddr_in to = o_.rerequest.addr();
            sendto(req_.get(), buf, sizeof buf, 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
        }
        if (tcp_ && clock_.to_ns(sys::rdtsc() - last_tx_) > soup::kHeartbeatNs) {
            std::byte hb[3];
            net::send_all(tcp_.get(), hb, soup::write_packet(hb, soup::type::ClientHeartbeat));
            last_tx_ = sys::rdtsc();
        }
    }

    int report() {
        if (logger_) logger_->stop();
        const double tpn = clock_.ticks_per_ns();
        const auto& rs = rx_.stats();
        const auto& bs = books_.stats();
        std::printf("client (%s): %llu messages delivered in order (next expected %llu), %llu bad\n", mode_name(o_.mode),
                    static_cast<unsigned long long>(messages_), static_cast<unsigned long long>(rx_.expected()),
                    static_cast<unsigned long long>(bad_messages_));
        std::printf("  packets: line A %llu, line B %llu, retransmissions %llu; duplicates %llu, gaps %llu, re-requests %llu "
                    "(%llu messages), held early %llu\n",
                    static_cast<unsigned long long>(line_packets_[0]), static_cast<unsigned long long>(line_packets_[1]),
                    static_cast<unsigned long long>(line_packets_[2]), static_cast<unsigned long long>(rs.duplicate_packets),
                    static_cast<unsigned long long>(rs.gaps), static_cast<unsigned long long>(rs.requests),
                    static_cast<unsigned long long>(rs.requested_messages), static_cast<unsigned long long>(rs.buffered_packets));
        std::printf("  books: %u symbols, %zu live orders; unknown refs %llu, mismatches %llu, crossed %llu\n", bs.symbols,
                    books_.orders().size(), static_cast<unsigned long long>(bs.unknown_ref),
                    static_cast<unsigned long long>(bs.missing_level), static_cast<unsigned long long>(bs.crossed_updates));
        std::printf("  orders: %llu sent, %llu accepted, %llu rejected, %llu executions (%llu shares), %llu IOC cancels\n",
                    static_cast<unsigned long long>(orders_), static_cast<unsigned long long>(accepted_),
                    static_cast<unsigned long long>(rejected_), static_cast<unsigned long long>(executed_),
                    static_cast<unsigned long long>(filled_shares_), static_cast<unsigned long long>(canceled_));
        if (wakeup_.count()) std::printf("  wake-up, kernel rx timestamp -> user space, us: %s\n", wakeup_.summary(1000.0, "us", 1).c_str());
        if (packet_.count())
            std::printf("  packet handling (arbitration + ITCH + books + strategy), ns: %s\n", packet_.summary(tpn).c_str());
        if (t2t_.count())
            std::printf("  tick-to-trade, kernel rx timestamp -> order send(), us: %s\n", t2t_.summary(1000.0, "us", 1).c_str());
        if (in_process_.count())
            std::printf("  in process, packet in user space -> order send(), ns: %s\n", in_process_.summary(tpn).c_str());
        if (round_trip_.count())
            std::printf("  order round trip, send() -> Accepted, us: %s\n", round_trip_.summary(tpn * 1000.0, "us", 1).c_str());
        if (shm_) std::printf("  shared memory: %llu book updates published to %s\n", static_cast<unsigned long long>(shm_published_), o_.shm.c_str());
        if (logger_) std::printf("  logger: %llu lines written, %llu dropped\n", static_cast<unsigned long long>(logger_->written()),
                                 static_cast<unsigned long long>(logger_->dropped()));
        const bool ok = rx_.ended() && bad_messages_ == 0 && bs.unknown_ref == 0 && bs.missing_level == 0 && inflight_ == 0;
        if (log_file_) std::fclose(log_file_);
        return ok ? 0 : 1;
    }

    struct Pending {
        std::uint64_t seq, sent_tsc;
    };

    const Options& o_;
    sys::TscClock clock_;
    mold::Receiver rx_{};
    itch::MarketBooks<Hook> books_;
    net::Fd a_, b_, req_, tcp_;
    net::UdpBatch batch_{32};
    net::EventLoop loop_;
    std::unique_ptr<net::UringUdpReceiver> uring_;
    soup::Framer framer_;
    ipc::Shared<ipc::MarketShm> shm_;
    std::FILE* log_file_ = nullptr;
    std::unique_ptr<log::AsyncLogger> logger_;
    std::array<Pending, kMaxInflight> pending_{};
    std::vector<std::optional<ouch::EnterOrderTemplate>> templates_ = std::vector<std::optional<ouch::EnterOrderTemplate>>(65536);
    std::uint64_t seq_ = 0, rx_tsc_ = 0, rx_kernel_ns_ = 0, last_order_ = 0, last_tx_ = 0, interval_ticks_ = 0;
    std::uint64_t messages_ = 0, bad_messages_ = 0, orders_ = 0, answered_ = 0, inflight_ = 0, accepted_ = 0, rejected_ = 0,
                  executed_ = 0, canceled_ = 0, filled_shares_ = 0, shm_published_ = 0;
    std::uint64_t line_packets_[3]{};
    bool logged_in_ = false, order_sent_ = false;
    LatencyHistogram wakeup_, packet_, t2t_, in_process_, round_trip_;
};

void Hook::on_top(std::uint16_t loc, const itch::Book& b, std::uint64_t ts) { c->on_top(loc, b, ts); }
void Hook::on_trade(std::uint16_t loc, const itch::Book& b, std::uint32_t px, std::uint64_t shares, char side, std::uint64_t ts) {
    c->on_trade(loc, b, px, shares, side, ts);
}

}  // namespace

int main(int argc, char** argv) {
    const Options o = parse(argc, argv);
    if (o.core >= 0 && !sys::pin_thread(o.core)) std::fprintf(stderr, "warning: could not pin to core %d\n", o.core);
    auto client = std::make_unique<Client>(o);
    if (!client->setup()) return 1;
    if (o.lock && !sys::lock_memory()) std::fputs("warning: mlockall failed\n", stderr);
    return client->run();
}

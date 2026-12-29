#pragma once
// UDP for market data: multicast join, large receive buffers, kernel busy polling, and
// batched receive (recvmmsg: up to N datagrams per system call) with per-packet kernel
// receive timestamps (SO_TIMESTAMPING; hardware timestamps too when the NIC has them).
#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/net_tstamp.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace cpeed::net {

inline std::uint64_t realtime_ns() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept {
        if (this != &o) {
            reset();
            fd_ = std::exchange(o.fd_, -1);
        }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    void reset() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }

private:
    int fd_{-1};
};

struct Endpoint {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;

    // "239.1.1.1:31001" or ":31001" (any address).
    static Endpoint parse(const std::string& s) {
        Endpoint e;
        const auto c = s.rfind(':');
        if (c == std::string::npos) {
            e.port = static_cast<std::uint16_t>(std::stoi(s));
            return e;
        }
        e.host = c ? s.substr(0, c) : "0.0.0.0";
        e.port = static_cast<std::uint16_t>(std::stoi(s.substr(c + 1)));
        return e;
    }
    sockaddr_in addr() const {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, host.c_str(), &a.sin_addr);
        return a;
    }
    bool multicast() const { return IN_MULTICAST(ntohl(addr().sin_addr.s_addr)); }
    std::string str() const { return host + ":" + std::to_string(port); }
};

struct UdpOptions {
    std::string interface = "127.0.0.1";  // local address of the multicast interface
    int rcvbuf = 8 << 20;
    int busy_poll_us = 0;    // SO_BUSY_POLL: the kernel spins on the NIC queue in recv
    bool timestamps = true;  // SO_TIMESTAMPING receive timestamps
    bool nonblocking = true;
};

inline bool set_nonblocking(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

inline bool enable_rx_timestamps(int fd) {
    const int flags = SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_HARDWARE |
                      SOF_TIMESTAMPING_RAW_HARDWARE;
    return setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof flags) == 0;
}

// Socket that receives `ep` (joins the group when `ep` is a multicast address).
inline Fd udp_receiver(const Endpoint& ep, const UdpOptions& o = {}, std::string* err = nullptr) {
    auto fail = [&](const char* what) {
        if (err) *err = std::string(what) + ": " + std::strerror(errno);
        return Fd{};
    };
    Fd fd(socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd) return fail("socket");
    const int one = 1;
    setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd.get(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    // SO_RCVBUFFORCE ignores net.core.rmem_max when privileged; fall back otherwise.
    if (setsockopt(fd.get(), SOL_SOCKET, SO_RCVBUFFORCE, &o.rcvbuf, sizeof o.rcvbuf) != 0)
        setsockopt(fd.get(), SOL_SOCKET, SO_RCVBUF, &o.rcvbuf, sizeof o.rcvbuf);
    if (o.busy_poll_us > 0) setsockopt(fd.get(), SOL_SOCKET, SO_BUSY_POLL, &o.busy_poll_us, sizeof o.busy_poll_us);
    if (o.timestamps) enable_rx_timestamps(fd.get());
    sockaddr_in a = ep.addr();
    if (!ep.multicast()) {
        if (bind(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return fail("bind");
    } else {
        sockaddr_in any = a;
        any.sin_addr.s_addr = a.sin_addr.s_addr;  // bind to the group: only its traffic
        if (bind(fd.get(), reinterpret_cast<sockaddr*>(&any), sizeof any) != 0) return fail("bind");
        ip_mreq m{};
        m.imr_multiaddr = a.sin_addr;
        inet_pton(AF_INET, o.interface.c_str(), &m.imr_interface);
        if (setsockopt(fd.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) != 0) return fail("IP_ADD_MEMBERSHIP");
    }
    if (o.nonblocking) set_nonblocking(fd.get());
    return fd;
}

// Socket for sending to multicast groups (via `interface`) or unicast addresses.
inline Fd udp_sender(const UdpOptions& o = {}, int ttl = 1) {
    Fd fd(socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd) return fd;
    in_addr ifa{};
    inet_pton(AF_INET, o.interface.c_str(), &ifa);
    setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof ifa);
    setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    const unsigned char loop = 1;
    setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
    const int sndbuf = 8 << 20;
    setsockopt(fd.get(), SOL_SOCKET, SO_SNDBUFFORCE, &sndbuf, sizeof sndbuf);
    if (o.timestamps) enable_rx_timestamps(fd.get());  // re-request answers arrive here
    if (o.nonblocking) set_nonblocking(fd.get());
    return fd;
}

// Extracts SO_TIMESTAMPING times from a received message's control data.
inline void read_timestamps(const msghdr& h, std::uint64_t& sw_ns, std::uint64_t& hw_ns) {
    sw_ns = hw_ns = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(const_cast<msghdr*>(&h)); c; c = CMSG_NXTHDR(const_cast<msghdr*>(&h), c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SO_TIMESTAMPING) continue;
        timespec ts[3];
        std::memcpy(ts, CMSG_DATA(c), sizeof ts);
        sw_ns = static_cast<std::uint64_t>(ts[0].tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts[0].tv_nsec);
        hw_ns = static_cast<std::uint64_t>(ts[2].tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts[2].tv_nsec);
    }
}

// recvmmsg: one system call returns up to `batch` datagrams, each with its source
// address and kernel timestamps. Buffers are allocated once.
class UdpBatch {
public:
    explicit UdpBatch(unsigned batch = 64, unsigned mtu = 2048)
        : n_(batch), mtu_(mtu), buf_(static_cast<std::size_t>(batch) * mtu), iov_(batch), hdr_(batch), ctl_(batch),
          from_(batch), sw_(batch), hw_(batch) {
        for (unsigned i = 0; i < n_; ++i) {
            iov_[i] = {buf_.data() + static_cast<std::size_t>(i) * mtu_, mtu_};
            msghdr& h = hdr_[i].msg_hdr;
            h.msg_iov = &iov_[i];
            h.msg_iovlen = 1;
            h.msg_name = &from_[i];
            h.msg_namelen = sizeof(sockaddr_in);
            h.msg_control = ctl_[i].data();
            h.msg_controllen = ctl_[i].size();
        }
    }

    // Number of datagrams read (0 = nothing pending), or -1 on error.
    int receive(int fd, int flags = MSG_DONTWAIT) {
        for (unsigned i = 0; i < n_; ++i) {
            hdr_[i].msg_hdr.msg_controllen = ctl_[i].size();
            hdr_[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
        }
        const int got = recvmmsg(fd, hdr_.data(), n_, flags, nullptr);
        if (got < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
        for (int i = 0; i < got; ++i) read_timestamps(hdr_[static_cast<std::size_t>(i)].msg_hdr, sw_[static_cast<std::size_t>(i)],
                                                      hw_[static_cast<std::size_t>(i)]);
        return got;
    }

    const std::byte* data(int i) const { return reinterpret_cast<const std::byte*>(iov_[static_cast<std::size_t>(i)].iov_base); }
    std::size_t size(int i) const { return hdr_[static_cast<std::size_t>(i)].msg_len; }
    std::uint64_t kernel_ns(int i) const { return sw_[static_cast<std::size_t>(i)]; }
    std::uint64_t hardware_ns(int i) const { return hw_[static_cast<std::size_t>(i)]; }
    const sockaddr_in& from(int i) const { return from_[static_cast<std::size_t>(i)]; }
    unsigned capacity() const { return n_; }

private:
    unsigned n_, mtu_;
    std::vector<unsigned char> buf_;
    std::vector<iovec> iov_;
    std::vector<mmsghdr> hdr_;
    std::vector<std::array<unsigned char, 128>> ctl_;
    std::vector<sockaddr_in> from_;
    std::vector<std::uint64_t> sw_, hw_;
};

}  // namespace cpeed::net

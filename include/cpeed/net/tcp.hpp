#pragma once
// TCP for order entry: Nagle off (TCP_NODELAY), delayed ACKs off (TCP_QUICKACK, which
// Linux resets after use, so it is re-armed after every receive), optional busy polling.
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <cerrno>
#include <cstdint>
#include <string>
#include "udp.hpp"

namespace cpeed::net {

inline void tune_tcp(int fd, int busy_poll_us = 0) {
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof one);
    if (busy_poll_us > 0) setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &busy_poll_us, sizeof busy_poll_us);
}

inline void quickack(int fd) {
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof one);
}

inline Fd tcp_listen(const Endpoint& ep, int backlog = 16) {
    Fd fd(socket(AF_INET, SOCK_STREAM, 0));
    if (!fd) return fd;
    const int one = 1;
    setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a = ep.addr();
    if (bind(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(fd.get(), backlog) != 0) return Fd{};
    set_nonblocking(fd.get());
    return fd;
}

inline Fd tcp_accept(int listen_fd, int busy_poll_us = 0) {
    Fd fd(accept(listen_fd, nullptr, nullptr));
    if (fd) {
        tune_tcp(fd.get(), busy_poll_us);
        set_nonblocking(fd.get());
    }
    return fd;
}

// Blocking connect (with retries while the server starts), then non-blocking I/O.
inline Fd tcp_connect(const Endpoint& ep, int attempts = 50, int busy_poll_us = 0) {
    for (int k = 0; k < attempts; ++k) {
        Fd fd(socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in a = ep.addr();
        if (connect(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
            tune_tcp(fd.get(), busy_poll_us);
            set_nonblocking(fd.get());
            return fd;
        }
        usleep(100'000);
    }
    return Fd{};
}

// Writes all of `n` bytes (spinning on EAGAIN, which only happens if the peer stops
// reading). Returns false if the connection failed.
inline bool send_all(int fd, const void* p, std::size_t n) {
    auto* b = static_cast<const char*>(p);
    while (n) {
        const ssize_t k = ::send(fd, b, n, MSG_NOSIGNAL);
        if (k > 0) {
            b += k;
            n -= static_cast<std::size_t>(k);
        } else if (k < 0 && (errno == EAGAIN || errno == EINTR)) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace cpeed::net

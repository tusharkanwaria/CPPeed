#pragma once
// epoll event loop without std::function: each fd carries a plain function pointer and a
// context pointer. run_once(0) polls without sleeping (busy-poll mode); run_once(-1)
// sleeps in the kernel until something is ready (lowest CPU, higher wake-up latency).
#include <sys/epoll.h>
#include <unistd.h>
#include <array>
#include <cstdint>
#include "udp.hpp"

namespace cpeed::net {

class EventLoop {
public:
    using Handler = void (*)(void* ctx, int fd, std::uint32_t events);

    EventLoop() : ep_(epoll_create1(0)) {}

    bool add(int fd, Handler h, void* ctx, std::uint32_t events = EPOLLIN) {
        if (count_ >= kMax) return false;
        slots_[count_] = {fd, h, ctx};
        epoll_event e{};
        e.events = events;
        e.data.u64 = count_;
        if (epoll_ctl(ep_.get(), EPOLL_CTL_ADD, fd, &e) != 0) return false;
        ++count_;
        return true;
    }

    // Dispatches ready fds; returns how many were ready.
    int run_once(int timeout_ms) {
        std::array<epoll_event, kMax> ev;
        const int n = epoll_wait(ep_.get(), ev.data(), kMax, timeout_ms);
        for (int i = 0; i < n; ++i) {
            const Slot& s = slots_[ev[static_cast<std::size_t>(i)].data.u64];
            s.handler(s.ctx, s.fd, ev[static_cast<std::size_t>(i)].events);
        }
        return n < 0 ? 0 : n;
    }

private:
    static constexpr int kMax = 16;
    struct Slot {
        int fd;
        Handler handler;
        void* ctx;
    };
    Fd ep_;
    std::array<Slot, kMax> slots_{};
    std::uint64_t count_{0};
};

}  // namespace cpeed::net

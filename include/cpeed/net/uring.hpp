#pragma once
// Minimal io_uring on raw system calls (no liburing): shared submission/completion rings,
// used here to keep many UDP receives in flight and reap completions without a system
// call per packet. With SQPOLL a kernel thread drains the submission ring, so the hot
// loop makes no system calls at all (it costs a core, like any busy poller).
#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cstdint>
#include <cstring>
#include <vector>
#include "udp.hpp"

namespace cpeed::net {

class Uring {
public:
    Uring() = default;
    ~Uring() { close(); }
    Uring(const Uring&) = delete;
    Uring& operator=(const Uring&) = delete;

    bool init(unsigned entries, bool sqpoll = false, unsigned sqpoll_idle_ms = 2000) {
        io_uring_params p{};
        if (sqpoll) {
            p.flags |= IORING_SETUP_SQPOLL;
            p.sq_thread_idle = sqpoll_idle_ms;
        } else {
            // Completions are produced when this thread asks for them (io_uring_enter with
            // GETEVENTS) instead of by interrupting it with task work: the right model for
            // one thread that polls the ring in a loop (kernel 6.1+; older kernels fall
            // back to the default below).
            p.flags |= IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
        }
        fd_ = static_cast<int>(syscall(__NR_io_uring_setup, entries, &p));
        if (fd_ < 0 && !sqpoll) {
            p = io_uring_params{};
            fd_ = static_cast<int>(syscall(__NR_io_uring_setup, entries, &p));
        }
        if (fd_ < 0) return false;
        defer_taskrun_ = p.flags & IORING_SETUP_DEFER_TASKRUN;
        sqpoll_ = sqpoll;
        sq_size_ = p.sq_off.array + p.sq_entries * sizeof(unsigned);
        cq_size_ = p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe);
        const bool single = p.features & IORING_FEAT_SINGLE_MMAP;
        if (single) sq_size_ = cq_size_ = sq_size_ > cq_size_ ? sq_size_ : cq_size_;
        sq_ptr_ = mmap(nullptr, sq_size_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd_, IORING_OFF_SQ_RING);
        if (sq_ptr_ == MAP_FAILED) return fail();
        cq_ptr_ = single ? sq_ptr_
                         : mmap(nullptr, cq_size_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd_, IORING_OFF_CQ_RING);
        if (cq_ptr_ == MAP_FAILED) return fail();
        sqes_size_ = p.sq_entries * sizeof(io_uring_sqe);
        sqes_ = static_cast<io_uring_sqe*>(
            mmap(nullptr, sqes_size_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd_, IORING_OFF_SQES));
        if (sqes_ == MAP_FAILED) return fail();
        auto* sq = static_cast<char*>(sq_ptr_);
        auto* cq = static_cast<char*>(cq_ptr_);
        sq_head_ = reinterpret_cast<unsigned*>(sq + p.sq_off.head);
        sq_tail_ = reinterpret_cast<unsigned*>(sq + p.sq_off.tail);
        sq_mask_ = *reinterpret_cast<unsigned*>(sq + p.sq_off.ring_mask);
        sq_flags_ = reinterpret_cast<unsigned*>(sq + p.sq_off.flags);
        sq_array_ = reinterpret_cast<unsigned*>(sq + p.sq_off.array);
        sq_entries_ = p.sq_entries;
        cq_head_ = reinterpret_cast<unsigned*>(cq + p.cq_off.head);
        cq_tail_ = reinterpret_cast<unsigned*>(cq + p.cq_off.tail);
        cq_mask_ = *reinterpret_cast<unsigned*>(cq + p.cq_off.ring_mask);
        cqes_ = reinterpret_cast<io_uring_cqe*>(cq + p.cq_off.cqes);
        return true;
    }

    bool ok() const { return fd_ >= 0; }
    bool deferred_task_run() const { return defer_taskrun_; }

    // Next free submission entry, zeroed; nullptr if the ring is full.
    io_uring_sqe* get_sqe() {
        const unsigned head = __atomic_load_n(sq_head_, __ATOMIC_ACQUIRE);
        if (local_tail_ - head >= sq_entries_) return nullptr;
        io_uring_sqe* s = &sqes_[local_tail_ & sq_mask_];
        ++local_tail_;
        std::memset(s, 0, sizeof *s);
        return s;
    }

    static void prep_recvmsg(io_uring_sqe* s, int fd, msghdr* msg, std::uint64_t user_data) {
        s->opcode = IORING_OP_RECVMSG;
        s->fd = fd;
        s->addr = reinterpret_cast<std::uint64_t>(msg);
        s->len = 1;
        s->user_data = user_data;
    }

    // Publishes queued entries to the kernel; enters the kernel only when needed
    // (always without SQPOLL; with SQPOLL only to wake an idle poller thread or to wait).
    int submit(unsigned wait_nr = 0) {
        unsigned tail = *sq_tail_;
        const unsigned n = local_tail_ - local_head_;
        for (unsigned k = 0; k < n; ++k) {
            sq_array_[tail & sq_mask_] = local_head_ & sq_mask_;
            ++tail;
            ++local_head_;
        }
        __atomic_store_n(sq_tail_, tail, __ATOMIC_RELEASE);
        unsigned flags = wait_nr || defer_taskrun_ ? IORING_ENTER_GETEVENTS : 0;
        if (sqpoll_) {
            if (__atomic_load_n(sq_flags_, __ATOMIC_ACQUIRE) & IORING_SQ_NEED_WAKEUP) flags |= IORING_ENTER_SQ_WAKEUP;
            else if (!wait_nr) return static_cast<int>(n);
        }
        return static_cast<int>(syscall(__NR_io_uring_enter, fd_, sqpoll_ ? 0 : n, wait_nr, flags, nullptr, 0));
    }

    // Calls f(cqe) for every completion available now; no system call.
    template <class F>
    unsigned drain(F&& f) {
        unsigned head = *cq_head_;
        const unsigned tail = __atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE);
        const unsigned n = tail - head;
        for (; head != tail; ++head) f(cqes_[head & cq_mask_]);
        __atomic_store_n(cq_head_, head, __ATOMIC_RELEASE);
        return n;
    }

    void close() {
        if (sqes_ && sqes_ != MAP_FAILED) munmap(sqes_, sqes_size_);
        if (cq_ptr_ && cq_ptr_ != MAP_FAILED && cq_ptr_ != sq_ptr_) munmap(cq_ptr_, cq_size_);
        if (sq_ptr_ && sq_ptr_ != MAP_FAILED) munmap(sq_ptr_, sq_size_);
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        sq_ptr_ = cq_ptr_ = nullptr;
        sqes_ = nullptr;
    }

private:
    bool fail() {
        close();
        return false;
    }

    int fd_{-1};
    bool sqpoll_{false}, defer_taskrun_{false};
    void *sq_ptr_{nullptr}, *cq_ptr_{nullptr};
    std::size_t sq_size_{}, cq_size_{}, sqes_size_{};
    io_uring_sqe* sqes_{nullptr};
    unsigned *sq_head_{}, *sq_tail_{}, *sq_flags_{}, *sq_array_{};
    unsigned sq_mask_{}, sq_entries_{};
    unsigned local_head_{0}, local_tail_{0};
    unsigned *cq_head_{}, *cq_tail_{};
    unsigned cq_mask_{};
    io_uring_cqe* cqes_{nullptr};
};

// Keeps `depth` receives in flight on each of up to a few UDP sockets.
class UringUdpReceiver {
public:
    struct Packet {
        const std::byte* data;
        std::size_t size;
        std::uint64_t kernel_ns;
        int socket;  // index in the order sockets were added
    };

    static constexpr unsigned kMaxSockets = 4;

    explicit UringUdpReceiver(unsigned depth = 64, unsigned mtu = 2048, bool sqpoll = false) : depth_(depth), mtu_(mtu) {
        ok_ = ring_.init(depth * kMaxSockets, sqpoll);
        // The kernel holds pointers into the slots while receives are in flight: reserve
        // everything now so adding a socket never moves them.
        slots_.reserve(static_cast<std::size_t>(depth) * kMaxSockets);
    }
    bool ok() const { return ok_; }

    bool add_socket(int fd) {
        if (!ok_ || sockets_.size() >= kMaxSockets) return false;
        const auto s = static_cast<unsigned>(sockets_.size());
        sockets_.push_back(fd);
        slots_.resize(slots_.size() + depth_);
        for (unsigned k = 0; k < depth_; ++k) {
            Slot& sl = slots_[s * depth_ + k];
            sl.buf.resize(mtu_);
            sl.socket = s;
            arm(s * depth_ + k);
        }
        return ring_.submit() >= 0;
    }

    // Processes completed receives with f(const Packet&), re-arms them, returns count.
    template <class F>
    unsigned poll(F&& f, bool wait = false) {
        if (wait) ring_.submit(1);
        unsigned n = 0;
        ring_.drain([&](const io_uring_cqe& c) {
            const auto idx = static_cast<unsigned>(c.user_data);
            Slot& sl = slots_[idx];
            if (c.res > 0) {
                std::uint64_t sw, hw;
                read_timestamps(sl.msg, sw, hw);
                f(Packet{reinterpret_cast<const std::byte*>(sl.buf.data()), static_cast<std::size_t>(c.res), sw,
                         static_cast<int>(sl.socket)});
                ++n;
            }
            arm(idx);
        });
        ring_.submit();
        return n;
    }

private:
    struct Slot {
        std::vector<unsigned char> buf;
        iovec iov{};
        msghdr msg{};
        sockaddr_in from{};
        unsigned char ctl[128]{};
        unsigned socket{};
    };

    void arm(unsigned idx) {
        Slot& sl = slots_[idx];
        sl.iov = {sl.buf.data(), sl.buf.size()};
        sl.msg = {};
        sl.msg.msg_iov = &sl.iov;
        sl.msg.msg_iovlen = 1;
        sl.msg.msg_name = &sl.from;
        sl.msg.msg_namelen = sizeof sl.from;
        sl.msg.msg_control = sl.ctl;
        sl.msg.msg_controllen = sizeof sl.ctl;
        if (io_uring_sqe* s = ring_.get_sqe()) Uring::prep_recvmsg(s, sockets_[sl.socket], &sl.msg, idx);
    }

    Uring ring_;
    unsigned depth_, mtu_;
    bool ok_{false};
    std::vector<int> sockets_;
    std::vector<Slot> slots_;
};

}  // namespace cpeed::net

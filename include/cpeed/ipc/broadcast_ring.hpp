#pragma once
// Single-producer, multi-consumer broadcast ring (the shape of an Aeron or Disruptor
// market data fan-out). Every reader sees every message; the producer never waits, so a
// slow reader cannot stall the feed handler. A reader that falls more than the ring size
// behind detects it (each slot carries the sequence number written into it) and
// resynchronises, reporting how many messages it lost. Readers keep their own cursor,
// so the ring itself holds no per-reader state and can live in shared memory.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include "../sys/sanitizer.hpp"

namespace cpeed::ipc {

template <class T, std::size_t N>
class BroadcastRing {
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(N >= 2 && (N & (N - 1)) == 0, "power of two");
    static constexpr std::size_t kWords = (sizeof(T) + 7) / 8;

public:
    static constexpr std::size_t kCapacity = N;

    void publish(const T& v) {
        const std::uint64_t n = head_.load(std::memory_order_relaxed);
        Slot& s = slots_[n & (N - 1)];
        s.seq.store(2 * n + 1, std::memory_order_relaxed);  // odd: being written
        sys::seq_fence_release();
        std::uint64_t w[kWords]{};
        std::memcpy(w, &v, sizeof(T));
        for (std::size_t i = 0; i < kWords; ++i) s.words[i].store(w[i], sys::kPayloadStore);
        s.seq.store(2 * n + 2, std::memory_order_release);
        head_.store(n + 1, std::memory_order_release);
    }

    std::uint64_t published() const { return head_.load(std::memory_order_acquire); }

    class Reader {
    public:
        // Starts at the next message to be published (pass `from` to replay older ones).
        explicit Reader(const BroadcastRing& r) : ring_(&r), next_(r.published()) {}
        Reader(const BroadcastRing& r, std::uint64_t from) : ring_(&r), next_(from) {}

        // 1: `out` holds the next message. 0: nothing new. -1: this reader was overrun;
        // it has skipped to the oldest message still in the ring (lost() counts the gap).
        int poll(T& out) {
            const Slot& s = ring_->slots_[next_ & (N - 1)];
            const std::uint64_t want = 2 * next_ + 2;
            const std::uint64_t s0 = s.seq.load(std::memory_order_acquire);
            if (s0 < want) return 0;  // not written yet (or being written)
            if (s0 == want) {
                std::uint64_t w[kWords];
                for (std::size_t i = 0; i < kWords; ++i) w[i] = s.words[i].load(sys::kPayloadLoad);
                sys::seq_fence_acquire();
                if (s.seq.load(std::memory_order_relaxed) == s0) {
                    std::memcpy(&out, w, sizeof(T));
                    ++next_;
                    return 1;
                }
            }
            resync();
            return -1;
        }

        std::uint64_t position() const { return next_; }
        std::uint64_t lost() const { return lost_; }
        std::uint64_t lag() const { return ring_->published() - next_; }

    private:
        void resync() {
            const std::uint64_t head = ring_->published();
            // Skip to half a ring behind the producer: far enough not to be lapped again
            // immediately, close enough to keep most of what is still there.
            const std::uint64_t restart = head > N / 2 ? head - N / 2 : 0;
            if (restart > next_) lost_ += restart - next_;
            next_ = restart > next_ ? restart : next_ + 1;
        }
        const BroadcastRing* ring_;
        std::uint64_t next_;
        std::uint64_t lost_{0};
    };

private:
    struct alignas(64) Slot {
        std::atomic<std::uint64_t> seq{0};
        std::atomic<std::uint64_t> words[kWords]{};
    };
    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) Slot slots_[N];
};

}  // namespace cpeed::ipc

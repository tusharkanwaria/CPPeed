#pragma once
// Seqlock: one writer, any number of readers, and the writer never waits for them.
// Readers retry if the sequence changed while they copied. The payload is held as
// relaxed atomic words, so concurrent reads are not data races under the C++ memory
// model (and ThreadSanitizer agrees); the fences follow Boehm, "Can seqlocks get along
// with programming language memory models?" (2012). Works across processes when placed
// in shared memory (64-bit atomics are lock-free and address-free).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include "../sys/sanitizer.hpp"
#include "../sys/tsc.hpp"

namespace cpeed::ipc {

template <class T>
class Seqlock {
    static_assert(std::is_trivially_copyable_v<T>, "seqlock payloads are copied as raw words");
    static constexpr std::size_t kWords = (sizeof(T) + 7) / 8;

public:
    void store(const T& v) {
        const std::uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed);  // odd: write in progress
        sys::seq_fence_release();
        std::uint64_t w[kWords]{};
        std::memcpy(w, &v, sizeof(T));
        for (std::size_t i = 0; i < kWords; ++i) data_[i].store(w[i], sys::kPayloadStore);
        seq_.store(s + 2, std::memory_order_release);
    }

    // False if a write was in progress or overlapped the copy.
    bool try_load(T& out) const {
        const std::uint64_t s0 = seq_.load(std::memory_order_acquire);
        if (s0 & 1) return false;
        std::uint64_t w[kWords];
        for (std::size_t i = 0; i < kWords; ++i) w[i] = data_[i].load(sys::kPayloadLoad);
        sys::seq_fence_acquire();
        if (seq_.load(std::memory_order_relaxed) != s0) return false;
        std::memcpy(&out, w, sizeof(T));
        return true;
    }

    T load() const {
        T v;
        while (!try_load(v)) sys::cpu_relax();
        return v;
    }

    // Number of completed writes.
    std::uint64_t version() const { return seq_.load(std::memory_order_acquire) / 2; }

private:
    alignas(64) std::atomic<std::uint64_t> seq_{0};
    std::atomic<std::uint64_t> data_[kWords]{};
};

}  // namespace cpeed::ipc

#pragma once
// Detects ThreadSanitizer. TSan does not model standalone atomic_thread_fence, so the
// seqlock and the broadcast ring use per-access acquire/release orderings instead of
// fences when it is on (equally correct, a little slower, and visible to TSan).
#if defined(__SANITIZE_THREAD__)
#define CPEED_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define CPEED_TSAN 1
#endif
#endif
#include <atomic>

namespace cpeed::sys {
#ifdef CPEED_TSAN
inline constexpr bool kTsan = true;
#else
inline constexpr bool kTsan = false;
#endif
// Payload word ordering for seqlock-style publication.
inline constexpr std::memory_order kPayloadStore = kTsan ? std::memory_order_release : std::memory_order_relaxed;
inline constexpr std::memory_order kPayloadLoad = kTsan ? std::memory_order_acquire : std::memory_order_relaxed;
inline void seq_fence_release() {
    if constexpr (!kTsan) std::atomic_thread_fence(std::memory_order_release);
}
inline void seq_fence_acquire() {
    if constexpr (!kTsan) std::atomic_thread_fence(std::memory_order_acquire);
}
}  // namespace cpeed::sys

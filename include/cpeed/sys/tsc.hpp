#pragma once
// Time-stamp counter clock. Reading the TSC costs ~7-25 cycles and needs no system call,
// so it can bracket every message on the hot path. Timed regions are kept in raw ticks
// (histograms record ticks); conversion to nanoseconds happens only when reporting.
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <string>
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define CPEED_HAVE_RDTSC 1
#endif

namespace cpeed::sys {

inline std::uint64_t mono_raw_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

// Plain read: may be reordered with surrounding instructions by a few cycles. Use it on the
// hot path where a single-cycle skew does not matter.
inline std::uint64_t rdtsc() {
#ifdef CPEED_HAVE_RDTSC
    return __rdtsc();
#else
    return mono_raw_ns();
#endif
}

// Start of a timed region: LFENCE stops earlier instructions leaking into the region.
inline std::uint64_t rdtsc_begin() {
#ifdef CPEED_HAVE_RDTSC
    _mm_lfence();
    const std::uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
#else
    return mono_raw_ns();
#endif
}

// End of a timed region: RDTSCP waits for the region's instructions to retire.
inline std::uint64_t rdtsc_end() {
#ifdef CPEED_HAVE_RDTSC
    unsigned aux;
    const std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
#else
    return mono_raw_ns();
#endif
}

inline void cpu_relax() {
#ifdef CPEED_HAVE_RDTSC
    _mm_pause();
#endif
}

// Invariant TSC (constant rate, keeps ticking in deep C-states): required for the
// counter to be a valid clock across cores and power states.
inline bool tsc_is_invariant() {
#ifdef CPEED_HAVE_RDTSC
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("flags", 0) == 0)
            return line.find(" constant_tsc") != std::string::npos && line.find(" nonstop_tsc") != std::string::npos;
#endif
    return false;
}

// Converts ticks to nanoseconds. Calibrated against CLOCK_MONOTONIC_RAW (not NTP-slewed).
class TscClock {
public:
    // Calibrate over `window_ms`; 20 ms gives better than 0.01% on an invariant TSC.
    explicit TscClock(unsigned window_ms = 20) { calibrate(window_ms); }

    void calibrate(unsigned window_ms) {
#ifdef CPEED_HAVE_RDTSC
        const std::uint64_t n0 = mono_raw_ns(), t0 = rdtsc_begin();
        std::uint64_t n1 = n0;
        while (n1 - n0 < window_ms * 1'000'000ull) n1 = mono_raw_ns();
        const std::uint64_t t1 = rdtsc_end();
        ticks_per_ns_ = static_cast<double>(t1 - t0) / static_cast<double>(n1 - n0);
        base_ticks_ = t1;
        base_ns_ = n1;
#else
        ticks_per_ns_ = 1.0;
        base_ticks_ = base_ns_ = mono_raw_ns();
#endif
    }

    double ticks_per_ns() const { return ticks_per_ns_; }
    double ghz() const { return ticks_per_ns_; }
    double to_ns(double ticks) const { return ticks / ticks_per_ns_; }
    std::uint64_t to_ns(std::uint64_t ticks) const {
        return static_cast<std::uint64_t>(static_cast<double>(ticks) / ticks_per_ns_);
    }
    std::uint64_t from_ns(std::uint64_t ns) const {
        return static_cast<std::uint64_t>(static_cast<double>(ns) * ticks_per_ns_);
    }
    // A tick reading as CLOCK_MONOTONIC_RAW nanoseconds.
    std::uint64_t mono_ns(std::uint64_t ticks) const {
        return base_ns_ + static_cast<std::uint64_t>(static_cast<double>(static_cast<std::int64_t>(ticks - base_ticks_)) / ticks_per_ns_);
    }

    // Smallest observable interval: cost of back-to-back begin/end reads, in ticks.
    static std::uint64_t overhead_ticks(int samples = 10'000) {
        std::uint64_t best = ~0ull;
        for (int i = 0; i < samples; ++i) {
            const std::uint64_t a = rdtsc_begin(), b = rdtsc_end();
            if (b - a < best) best = b - a;
        }
        return best;
    }

private:
    double ticks_per_ns_{1.0};
    std::uint64_t base_ticks_{0}, base_ns_{0};
};

// One calibrated clock per process, for code that converts ticks now and then (stats).
inline const TscClock& tsc_clock() {
    static const TscClock clock(10);
    return clock;
}

}  // namespace cpeed::sys

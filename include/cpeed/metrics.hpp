#pragma once
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include "types.hpp"

namespace cpeed {

inline Nanos now_ns() {
    return static_cast<Nanos>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count());
}

// Log-linear histogram: 16 sub-buckets per power of two (about 6% resolution), fixed
// 7.8 KB, O(1) record with no branches beyond the max update. Units are whatever the
// caller records (nanoseconds, or raw TSC ticks converted at report time).
class LatencyHistogram {
public:
    void record(std::uint64_t ns) {
        ++buckets_[bucket(ns)];
        ++count_;
        sum_ += ns;
        if (ns > max_) max_ = ns;
    }

    // Coordinated-omission correction (as in HdrHistogram): when a measurement loop sends
    // at a fixed interval, a stall of length v also delayed the requests that should have
    // been sent during it. Record those back-filled samples too, or the tail looks better
    // than what a client sending on schedule would see.
    void record_corrected(std::uint64_t v, std::uint64_t expected_interval) {
        record(v);
        if (expected_interval == 0) return;
        for (std::uint64_t missing = v > expected_interval ? v - expected_interval : 0; missing >= expected_interval;
             missing -= expected_interval)
            record(missing);
    }

    void merge(const LatencyHistogram& o) {
        for (std::size_t i = 0; i < buckets_.size(); ++i) buckets_[i] += o.buckets_[i];
        count_ += o.count_;
        sum_ += o.sum_;
        if (o.max_ > max_) max_ = o.max_;
    }

    void reset() { *this = LatencyHistogram{}; }
    double mean() const { return count_ ? static_cast<double>(sum_) / static_cast<double>(count_) : 0; }

    // "p50 95, p90 120, p99 270, p99.9 450, p99.99 2100, max 31000" after `scale`
    // (e.g. ticks per ns) is divided out.
    std::string summary(double scale = 1.0, const char* unit = "ns", int decimals = 0) const {
        char buf[320];
        auto q = [&](double p) { return static_cast<double>(percentile(p)) / scale; };
        const int d = decimals;
        std::snprintf(buf, sizeof buf, "p50 %.*f, p90 %.*f, p99 %.*f, p99.9 %.*f, p99.99 %.*f, max %.*f %s (n=%llu)", d, q(50),
                      d, q(90), d, q(99), d, q(99.9), d, q(99.99), d, static_cast<double>(max_) / scale, unit,
                      static_cast<unsigned long long>(count_));
        return buf;
    }
    std::uint64_t percentile(double p) const {
        const auto target = static_cast<std::uint64_t>(p / 100.0 * static_cast<double>(count_));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < buckets_.size(); ++i) {
            seen += buckets_[i];
            if (seen > target) return lower_bound(i);
        }
        return max_;
    }
    std::uint64_t count() const { return count_; }
    std::uint64_t max() const { return max_; }

private:
    static std::size_t bucket(std::uint64_t v) {
        if (v < 16) return v;
        const int shift = std::bit_width(v) - 5;
        return static_cast<std::size_t>(shift + 1) * 16 + ((v >> shift) & 15);
    }
    static std::uint64_t lower_bound(std::size_t i) {
        if (i < 16) return i;
        return (16 + i % 16) << (i / 16 - 1);
    }
    std::array<std::uint64_t, 61 * 16> buckets_{};
    std::uint64_t count_{0}, max_{0}, sum_{0};
};

// Order-sensitive fingerprint of the outbound order stream, to verify replay.
struct OrderHash {
    std::uint64_t value = 1469598103934665603ull;
    void add(const OrderRequest& r) {
        for (std::uint64_t v : {static_cast<std::uint64_t>(r.cl_id), static_cast<std::uint64_t>(r.price),
                                static_cast<std::uint64_t>(r.qty), static_cast<std::uint64_t>(r.type),
                                static_cast<std::uint64_t>(r.instrument)})
            value = (value ^ v) * 1099511628211ull;
    }
};

}  // namespace cpeed

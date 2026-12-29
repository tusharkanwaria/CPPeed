#pragma once
// Asynchronous binary logger. The hot path copies the format string pointer, a TSC
// timestamp and the raw argument bytes into a fixed-size record in a lock-free SPSC
// ring (no formatting, no allocation, no system call); a background thread formats with
// printf and writes. If the ring is full the record is dropped and counted rather than
// blocking the trading thread.
//
//   CPEED_LOG(logger, "order %llu sent at %u", id, price);
//
// Format strings must be string literals (only the pointer is copied); the macro checks
// at compile time that the number of conversions matches the number of arguments.
// Arguments must be trivially copyable; for text that is not a literal use log::Str,
// which copies up to 31 characters.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>
#include <array>
#include <type_traits>
#include <utility>
#include "../spsc_queue.hpp"
#include "../sys/tsc.hpp"

namespace cpeed::log {

struct Str {
    char s[32]{};
    Str() = default;
    Str(std::string_view v) {  // NOLINT: implicit on purpose
        const std::size_t n = v.size() < 31 ? v.size() : 31;
        std::memcpy(s, v.data(), n);
    }
};

struct Record {
    static constexpr std::size_t kArgBytes = 96;
    using Formatter = void (*)(const Record&, std::FILE*);
    Formatter format_fn{};
    const char* format{};
    std::uint64_t tsc{};
    alignas(8) unsigned char args[kArgBytes];
};

namespace detail {
template <class T>
decltype(auto) printable(const T& v) {
    if constexpr (std::is_same_v<T, Str>) return static_cast<const char*>(v.s);
    else return (v);
}

// Arguments are packed one after another at their natural alignment.
template <class... A>
struct Layout {
    static constexpr std::array<std::size_t, sizeof...(A) + 1> offsets = [] {
        std::array<std::size_t, sizeof...(A) + 1> o{};
        std::size_t off = 0, i = 0;
        ((off = (off + alignof(A) - 1) / alignof(A) * alignof(A), o[i++] = off, off += sizeof(A)), ...);
        o[i] = off;
        return o;
    }();
    static constexpr std::size_t size = offsets[sizeof...(A)];
};

template <class T>
T load(const unsigned char* p) {
    T v;
    std::memcpy(static_cast<void*>(&v), p, sizeof(T));
    return v;
}

template <class... A, std::size_t... I>
void format_impl(const Record& r, std::FILE* f, std::index_sequence<I...>) {
    std::fprintf(f, r.format, printable(load<A>(r.args + Layout<A...>::offsets[I]))...);
}

template <class... A>
void format_record(const Record& r, std::FILE* f) {
    if constexpr (sizeof...(A) == 0) std::fputs(r.format, f);
    else format_impl<A...>(r, f, std::index_sequence_for<A...>{});
}

// Conversions in a printf format ("%%" is a literal percent; "*" takes an argument).
constexpr std::size_t count_specs(const char* f) {
    std::size_t n = 0;
    for (; *f; ++f) {
        if (*f != '%') continue;
        if (f[1] == '%') {
            ++f;
            continue;
        }
        ++n;
        for (++f; *f && !((*f >= 'a' && *f <= 'z' && *f != 'l' && *f != 'h' && *f != 'j' && *f != 'z' && *f != 't') ||
                         (*f >= 'A' && *f <= 'Z' && *f != 'L'));
             ++f)
            if (*f == '*') ++n;
        if (!*f) break;
    }
    return n;
}

template <class... A>
std::integral_constant<std::size_t, sizeof...(A)> arg_count(const A&...);
}  // namespace detail

class AsyncLogger {
public:
    static constexpr std::size_t kCapacity = 1u << 14;

    explicit AsyncLogger(std::FILE* out = stderr)
        : out_(out), ring_(std::make_unique<SpscQueue<Record, kCapacity>>()), start_tsc_(sys::rdtsc()) {
        worker_ = std::thread([this] { run(); });
    }
    ~AsyncLogger() { stop(); }
    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    template <class... Args>
    bool log(const char* format, const Args&... args) {
        using L = detail::Layout<Args...>;
        static_assert((std::is_trivially_copyable_v<Args> && ...), "log arguments must be trivially copyable (use log::Str)");
        static_assert(L::size <= Record::kArgBytes, "too many log arguments");
        Record r;
        r.format_fn = &detail::format_record<Args...>;
        r.format = format;
        r.tsc = sys::rdtsc();
        std::size_t i = 0;
        ((std::memcpy(r.args + L::offsets[i++], static_cast<const void*>(&args), sizeof(Args))), ...);
        if (ring_->try_push(r)) [[likely]]
            return true;
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Formats everything still queued, then stops the worker.
    void stop() {
        if (!worker_.joinable()) return;
        running_.store(false, std::memory_order_release);
        worker_.join();
        std::fflush(out_);
    }

    std::uint64_t written() const { return written_.load(std::memory_order_relaxed); }
    std::uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    void run() {
        const sys::TscClock clock(5);
        Record r;
        for (;;) {
            bool any = false;
            while (ring_->try_pop(r)) {
                any = true;
                // Seconds since the logger was created (signed: TSCs of different cores
                // can differ by a few cycles).
                const double secs = clock.to_ns(static_cast<double>(static_cast<std::int64_t>(r.tsc - start_tsc_))) / 1e9;
                std::fprintf(out_, "[%12.6f] ", secs);
                r.format_fn(r, out_);
                std::fputc('\n', out_);
                written_.fetch_add(1, std::memory_order_relaxed);
            }
            if (!running_.load(std::memory_order_acquire) && !any) break;
            if (!any) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

    std::FILE* out_;
    std::unique_ptr<SpscQueue<Record, kCapacity>> ring_;
    std::atomic<bool> running_{true};
    std::atomic<std::uint64_t> written_{0}, dropped_{0};
    std::uint64_t start_tsc_;
    std::thread worker_;
};

}  // namespace cpeed::log

#define CPEED_LOG(logger, fmt, ...)                                                                        \
    do {                                                                                                   \
        static_assert(::cpeed::log::detail::count_specs(fmt) ==                                            \
                          decltype(::cpeed::log::detail::arg_count(__VA_ARGS__))::value,                   \
                      "log format and argument count differ");                                             \
        (logger).log(fmt __VA_OPT__(, ) __VA_ARGS__);                                                      \
    } while (0)

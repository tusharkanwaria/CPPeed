#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace cpeed {

inline constexpr int kDecimalScale = 8;               // Binance quotes up to 8 decimals
inline constexpr std::int64_t kDecimalOne = 100'000'000;

namespace detail {

// Eight bytes already known to be ASCII digits, as one number: three multiplies instead
// of eight multiply-adds (SWAR; the method simdjson uses). First character = top digit.
inline std::uint64_t digits8(std::uint64_t v) {
    v -= 0x3030303030303030ull;
    v = v * 10 + (v >> 8);
    return (((v & 0x000000FF000000FFull) * (100 + (1000000ull << 32))) +
            (((v >> 16) & 0x000000FF000000FFull) * (1 + (10000ull << 32)))) >>
           32;
}

// Non-zero in every byte of w that is not an ASCII digit.
inline std::uint64_t non_digits(std::uint64_t w) {
    return ((w & 0xF0F0F0F0F0F0F0F0ull) ^ 0x3030303030303030ull) |
           (((w + 0x0606060606060606ull) & 0xF0F0F0F0F0F0F0F0ull) ^ 0x3030303030303030ull);
}

// Eight ASCII digits at p as one number, or false if any byte is not a digit.
inline bool eight_digits(const char* p, std::uint64_t& out) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    if (non_digits(v)) return false;
    out = digits8(v);
    return true;
}

inline constexpr std::uint64_t kMaxWhole = static_cast<std::uint64_t>(INT64_MAX / kDecimalOne);  // 92233720368
inline constexpr std::array<std::uint32_t, 9> kPow10{100'000'000, 10'000'000, 1'000'000, 100'000, 10'000, 1'000, 100, 10, 1};

}  // namespace detail

// Exact decimal string -> integer scaled by 1e8 ("97123.45" -> 9712345000000).
// Rejects signs other than a leading '-', exponents, empty input, more than 8
// non-zero decimals, and values that do not fit.
//
// Fast path for the common shapes: the integer digits in a tight loop, eight fraction
// digits in one SWAR step (Binance always sends eight). Exactly equivalent to the
// straightforward digit loop (tests/reference, fuzz/fuzz_binance_json.cpp).
inline bool parse_e8(std::string_view s, std::int64_t& out) {
    // The common shape, 1-7 integer digits, a dot and at least 8 decimals, from two 8-byte
    // loads: the first finds the dot and holds the integer digits, the second the decimals.
    if (s.size() >= 10) {
        std::uint64_t w;
        std::memcpy(&w, s.data(), 8);
        const std::uint64_t nd = detail::non_digits(w);
        const auto k = static_cast<std::size_t>(nd ? __builtin_ctzll(nd) >> 3 : 8);
        std::uint64_t frac;
        if (k > 0 && k < 8 && s[k] == '.' && s.size() - k - 1 >= 8 && detail::eight_digits(s.data() + k + 1, frac)) {
            bool zeros = true;  // anything past 1e-8 must be zero
            for (std::size_t j = k + 9; j < s.size(); ++j) zeros &= s[j] == '0';
            if (zeros) {
                // Move the k integer digits to the top bytes, '0' below them.
                const std::uint64_t whole = detail::digits8((w << (8 * (8 - k))) | (0x3030303030303030ull >> (8 * k)));
                out = static_cast<std::int64_t>(whole * static_cast<std::uint64_t>(kDecimalOne) + frac);
                return true;
            }
        }
    }
    const char* p = s.data();
    const char* const end = p + s.size();
    bool neg = false;
    if (p != end && *p == '-') {
        neg = true;
        ++p;
    }
    const char* const int_start = p;
    std::uint64_t whole = 0;
    while (p != end && static_cast<unsigned>(*p - '0') < 10) {
        if (whole > detail::kMaxWhole) return false;  // stops growing past the limit; checked again below
        whole = whole * 10 + static_cast<unsigned>(*p - '0');
        ++p;
    }
    if (whole > detail::kMaxWhole) return false;
    const bool int_digits = p != int_start;
    std::uint64_t frac = 0;
    bool frac_digits = false;
    if (p != end) {
        if (*p != '.') return false;
        ++p;
        const char* const f = p;
        if (end - p >= 8 && detail::eight_digits(p, frac)) {
            p += 8;
            for (; p != end; ++p)  // more precision than 1e-8 is fine only if it is zero
                if (*p != '0') return false;
        } else {
            int n = 0;
            for (; p != end; ++p) {
                const unsigned d = static_cast<unsigned>(*p - '0');
                if (d >= 10) return false;
                if (n < kDecimalScale) frac = frac * 10 + d, ++n;
                else if (d != 0) return false;
            }
            frac *= detail::kPow10[static_cast<std::size_t>(n)];  // scale n digits to 1e-8 units
        }
        frac_digits = p != f;
    }
    if (!int_digits && !frac_digits) return false;
    const std::uint64_t v = whole * static_cast<std::uint64_t>(kDecimalOne) + frac;
    if (v > static_cast<std::uint64_t>(INT64_MAX)) return false;
    out = neg ? -static_cast<std::int64_t>(v) : static_cast<std::int64_t>(v);
    return true;
}

// The same, for strings in the exact shape exchanges print ("97123.45000000": up to 8
// integer digits, a dot, exactly 8 decimals) when the 8 bytes before the dot may be read
// (`readable_from` is where readable memory starts). Both halves are converted with one
// SWAR step each; anything else falls back to parse_e8.
inline bool parse_e8_fixed(std::string_view s, const char* readable_from, std::int64_t& out) {
    const std::size_t n = s.size();
    if (n >= 10 && n <= 17 && s[n - 9] == '.') {
        const char* dot = s.data() + n - 9;
        const std::size_t int_len = n - 9;
        if (dot - readable_from >= 8) {
            std::uint64_t w;
            std::memcpy(&w, dot - 8, 8);
            // Keep the int_len digits (the high bytes); fill the bytes before them with '0'.
            const std::uint64_t keep = int_len == 8 ? ~std::uint64_t{0} : ~std::uint64_t{0} << (8 * (8 - int_len));
            w = (w & keep) | (0x3030303030303030ull & ~keep);
            std::uint64_t frac;
            if (!detail::non_digits(w) && detail::eight_digits(dot + 1, frac)) {
                out = static_cast<std::int64_t>(detail::digits8(w) * static_cast<std::uint64_t>(kDecimalOne) + frac);
                return true;
            }
        }
    }
    return parse_e8(s, out);
}

// Integer scaled by 1e8 -> shortest exact decimal string ("9712345000000" -> "97123.45").
inline std::string format_e8(std::int64_t v) {
    std::string s;
    if (v < 0) {
        s = "-";
        v = -v;
    }
    s += std::to_string(v / kDecimalOne);
    std::int64_t frac = v % kDecimalOne;
    if (frac) {
        std::string f = std::to_string(frac);
        f.insert(0, kDecimalScale - f.size(), '0');
        while (f.back() == '0') f.pop_back();
        s += "." + f;
    }
    return s;
}

}  // namespace cpeed

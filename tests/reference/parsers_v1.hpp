#pragma once
// The parsers as they were before the latency work, kept verbatim (renamed *_v1) as the
// reference for differential tests and fuzzing: the fast versions must accept exactly
// the same inputs and produce exactly the same values.
#include <cstdint>
#include <string_view>
#include <vector>
#include "cpeed/binance/messages.hpp"

namespace cpeed::reference {

class JsonReaderV1 {
public:
    explicit JsonReaderV1(std::string_view s) : s_(s) {}

    bool ok() const { return !err_; }
    // Offset of the next unread character, after skipping whitespace.
    std::size_t position() {
        ws();
        return i_;
    }

    bool begin_object() { return open('{'); }
    bool begin_array() { return open('['); }

    // Returns false at the closing '}' (consumed) or on error.
    bool next_key(std::string_view& key) {
        if (!more('}')) return false;
        if (!string(key)) return false;
        return expect(':');
    }

    // Returns false at the closing ']' (consumed) or on error.
    bool next_element() { return more(']'); }

    bool string(std::string_view& out) {
        ws();
        if (err_ || i_ >= s_.size() || s_[i_] != '"') return fail();
        const std::size_t start = ++i_;
        while (i_ < s_.size() && s_[i_] != '"') {
            if (s_[i_] == '\\') ++i_;  // skip the escaped character
            ++i_;
        }
        if (i_ >= s_.size()) return fail();
        out = s_.substr(start, i_ - start);
        ++i_;
        return true;
    }

    bool integer(std::int64_t& out) {
        std::uint64_t v = 0;
        bool neg = false;
        if (!number_digits(v, neg)) return false;
        if (v > (neg ? 9223372036854775808ull : 9223372036854775807ull)) return fail();
        out = neg ? static_cast<std::int64_t>(0 - v) : static_cast<std::int64_t>(v);
        return true;
    }

    bool unsigned_integer(std::uint64_t& out) {
        bool neg = false;
        if (!number_digits(out, neg)) return false;
        return neg ? fail() : true;
    }

    bool boolean(bool& out) {
        ws();
        if (s_.substr(i_, 4) == "true") {
            i_ += 4;
            out = true;
            return true;
        }
        if (s_.substr(i_, 5) == "false") {
            i_ += 5;
            out = false;
            return true;
        }
        return fail();
    }

    // Skip one value of any type, including nested objects and arrays.
    bool skip() {
        ws();
        if (err_ || i_ >= s_.size()) return fail();
        const char c = s_[i_];
        if (c == '"') {
            std::string_view v;
            return string(v);
        }
        if (c == '{') {
            open('{');
            for (std::string_view k; next_key(k);)
                if (!skip()) return false;
            return ok();
        }
        if (c == '[') {
            open('[');
            while (next_element())
                if (!skip()) return false;
            return ok();
        }
        // number, true, false, null
        const std::size_t start = i_;
        while (i_ < s_.size() && s_[i_] != ',' && s_[i_] != '}' && s_[i_] != ']' && s_[i_] != ' ' &&
               s_[i_] != '\n' && s_[i_] != '\r' && s_[i_] != '\t')
            ++i_;
        return i_ > start ? true : fail();
    }

private:
    bool fail() {
        err_ = true;
        return false;
    }

    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) ++i_;
    }

    bool expect(char c) {
        ws();
        if (err_ || i_ >= s_.size() || s_[i_] != c) return fail();
        ++i_;
        return true;
    }

    bool open(char c) {
        if (!expect(c)) return false;
        first_ = true;
        return true;
    }

    // Handles the separator between members. `first_` is reset whenever a container
    // opens and set false after each member, so a leading comma is rejected.
    bool more(char close) {
        ws();
        if (err_ || i_ >= s_.size()) return fail();
        if (s_[i_] == close) {
            ++i_;
            first_ = false;
            return false;
        }
        if (!first_) {
            if (s_[i_] != ',') return fail();
            ++i_;
        }
        first_ = false;
        return true;
    }

    bool number_digits(std::uint64_t& v, bool& neg) {
        ws();
        if (err_) return false;
        if (i_ < s_.size() && s_[i_] == '-') {
            neg = true;
            ++i_;
        }
        const std::size_t start = i_;
        v = 0;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
            const auto d = static_cast<std::uint64_t>(s_[i_] - '0');
            if (v > (UINT64_MAX - d) / 10) return fail();
            v = v * 10 + d;
            ++i_;
        }
        if (i_ == start) return fail();
        if (i_ < s_.size() && (s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E')) return fail();
        return true;
    }

    std::string_view s_;
    std::size_t i_{0};
    bool err_{false};
    bool first_{true};
};

inline bool parse_e8_v1(std::string_view s, std::int64_t& out) {
    bool neg = false;
    if (!s.empty() && s[0] == '-') {
        neg = true;
        s.remove_prefix(1);
    }
    if (s.empty()) return false;
    std::int64_t whole = 0, frac = 0;
    int frac_digits = 0;
    bool seen_dot = false, any_digit = false;
    for (const char c : s) {
        if (c == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') return false;
        any_digit = true;
        const int d = c - '0';
        if (!seen_dot) {
            if (whole > (INT64_MAX / kDecimalOne - d) / 10) return false;
            whole = whole * 10 + d;
        } else if (frac_digits < kDecimalScale) {
            frac = frac * 10 + d;
            ++frac_digits;
        } else if (d != 0) {
            return false;  // more precision than we can represent exactly
        }
    }
    if (!any_digit) return false;
    for (; frac_digits < kDecimalScale; ++frac_digits) frac *= 10;
    // The one change from the original: it computed whole * 1e8 + frac in int64 and so
    // overflowed (undefined behaviour) for 92233720368.54775808 to .99999999. Found by
    // differential fuzzing against the fast parser, which rejects those values.
    if (__builtin_mul_overflow(whole, kDecimalOne, &out) || __builtin_add_overflow(out, frac, &out)) return false;
    if (neg) out = -out;
    return true;
}

inline bool convert_v1(std::string_view s, std::int64_t unit, std::int64_t& out) {
    std::int64_t v;
    if (!parse_e8_v1(s, v) || v < 0 || v % unit != 0) return false;
    out = v / unit;
    return true;
}

using binance::DepthUpdate;
using binance::Level;
using binance::Scale;
using binance::Snapshot;
using binance::Trade;

namespace detail_v1 {
inline bool levels(JsonReaderV1& r, const Scale& sc, std::vector<Level>& out) {
    out.clear();
    if (!r.begin_array()) return false;
    while (r.next_element()) {
        std::string_view p, q;
        if (!r.begin_array() || !r.next_element() || !r.string(p) || !r.next_element() || !r.string(q))
            return false;
        while (r.next_element())  // tolerate extra fields
            if (!r.skip()) return false;
        Level l;
        if (!convert_v1(p, sc.tick_e8, l.price) || !convert_v1(q, sc.step_e8, l.qty)) return false;
        out.push_back(l);
    }
    return r.ok();
}

inline bool millis(JsonReaderV1& r, Nanos& out) {
    std::uint64_t ms;
    if (!r.unsigned_integer(ms)) return false;
    out = ms * 1'000'000;
    return true;
}
}  // namespace detail_v1

// Combined-stream wrapper: {"stream":"btcusdt@depth@100ms","data":{...}}.
inline bool parse_envelope_v1(std::string_view msg, std::string_view& stream, std::string_view& data) {
    JsonReaderV1 r(msg);
    stream = data = {};
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        if (key == "stream") {
            if (!r.string(stream)) return false;
        } else if (key == "data") {
            const auto start = r.position();
            if (!r.skip()) return false;
            data = msg.substr(start, r.position() - start);
        } else if (!r.skip()) {
            return false;
        }
    }
    return r.ok() && !stream.empty() && !data.empty();
}

inline bool parse_depth_update_v1(std::string_view json, const Scale& sc, DepthUpdate& u) {
    JsonReaderV1 r(json);
    bool have_first = false, have_last = false;
    u.bids.clear();
    u.asks.clear();
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        if (key == "U") good = have_first = r.unsigned_integer(u.first_id);
        else if (key == "u") good = have_last = r.unsigned_integer(u.last_id);
        else if (key == "E") good = detail_v1::millis(r, u.event_ns);
        else if (key == "b") good = detail_v1::levels(r, sc, u.bids);
        else if (key == "a") good = detail_v1::levels(r, sc, u.asks);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_first && have_last && u.first_id <= u.last_id;
}

inline bool parse_trade_v1(std::string_view json, const Scale& sc, Trade& t) {
    JsonReaderV1 r(json);
    bool have_p = false, have_q = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        std::string_view s;
        if (key == "t") good = r.unsigned_integer(t.id);
        else if (key == "p") good = have_p = r.string(s) && convert_v1(s, sc.tick_e8, t.price);
        else if (key == "q") good = have_q = r.string(s) && convert_v1(s, sc.step_e8, t.qty);
        else if (key == "m") good = r.boolean(t.buyer_is_maker);
        else if (key == "E") good = detail_v1::millis(r, t.event_ns);
        else if (key == "T") good = detail_v1::millis(r, t.trade_ns);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_p && have_q;
}

// GET /api/v3/depth response.
inline bool parse_snapshot_v1(std::string_view json, const Scale& sc, Snapshot& s) {
    JsonReaderV1 r(json);
    bool have_id = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        if (key == "lastUpdateId") good = have_id = r.unsigned_integer(s.last_update_id);
        else if (key == "bids") good = detail_v1::levels(r, sc, s.bids);
        else if (key == "asks") good = detail_v1::levels(r, sc, s.asks);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_id;
}

}  // namespace cpeed::reference

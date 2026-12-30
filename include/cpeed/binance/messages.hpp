#pragma once
#include <bit>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include "../decimal.hpp"
#include "../json_reader.hpp"
#include "../types.hpp"

// Binance Spot public market data: diff depth stream, trade stream, REST depth
// snapshot and exchangeInfo. Prices and quantities arrive as decimal strings and are
// converted exactly to integer ticks and lots (a message that does not convert exactly
// is rejected, never rounded).
namespace cpeed::binance {

struct SymbolInfo {
    std::string symbol;       // upper case, as Binance returns it
    std::string base_asset, quote_asset;
    std::int64_t tick_e8{};   // PRICE_FILTER tickSize * 1e8
    std::int64_t step_e8{};   // LOT_SIZE stepSize * 1e8
};

// Exact division by a divisor fixed at construction, without a divide instruction:
// q = high 64 bits of v * ceil(2^64 / d), which for v < 2^63 is v / d or one more, and one
// multiply-compare fixes it. Used to turn every price and quantity into ticks and lots.
class ExactDivider {
public:
    explicit ExactDivider(std::int64_t d = 1)
        : d_(static_cast<std::uint64_t>(d)), m_(d > 1 ? ~std::uint64_t{0} / static_cast<std::uint64_t>(d) + 1 : 0), valid_(d > 0) {}

    // out = v / d when v >= 0 and d divides v; false otherwise (as `v < 0 || v % d`).
    bool exact(std::int64_t v, std::int64_t& out) const {
        if (v < 0 || !valid_) return false;
        const auto u = static_cast<std::uint64_t>(v);
        if (d_ == 1) {
            out = v;
            return true;
        }
        __extension__ using u128 = unsigned __int128;
        std::uint64_t q = static_cast<std::uint64_t>((static_cast<u128>(u) * m_) >> 64);
        if (q * d_ > u) --q;
        if (u - q * d_ != 0) return false;
        out = static_cast<std::int64_t>(q);
        return true;
    }

private:
    std::uint64_t d_, m_;
    bool valid_;
};

struct Scale {
    std::int64_t tick_e8{1};
    std::int64_t step_e8{1};

    Scale() = default;
    Scale(std::int64_t tick, std::int64_t step) : tick_e8(tick), step_e8(step), tick_(tick), step_(step) {}

    bool price(std::string_view s, Price& out) const {
        std::int64_t v;
        return parse_e8(s, v) && tick_.exact(v, out);
    }
    bool qty(std::string_view s, Qty& out) const {
        std::int64_t v;
        return parse_e8(s, v) && step_.exact(v, out);
    }
    std::int64_t price_e8(Price ticks) const { return ticks * tick_e8; }
    std::int64_t qty_e8(Qty lots) const { return lots * step_e8; }
    const ExactDivider& tick_divider() const { return tick_; }
    const ExactDivider& step_divider() const { return step_; }

private:
    ExactDivider tick_{1}, step_{1};
};

struct Level {
    Price price;  // ticks
    Qty qty;      // lots; 0 removes the level
};

struct DepthUpdate {
    std::uint64_t first_id{};  // U
    std::uint64_t last_id{};   // u
    Nanos event_ns{};          // E, converted from milliseconds
    std::vector<Level> bids, asks;
};

struct Trade {
    std::uint64_t id{};
    Price price{};
    Qty qty{};
    bool buyer_is_maker{};  // true: the aggressor sold
    Nanos event_ns{}, trade_ns{};
};

struct Snapshot {
    std::uint64_t last_update_id{};
    std::vector<Level> bids, asks;
};

namespace detail {

// Position of the first '"' in [p, end), or end. Eight bytes at a time when there is
// room (SWAR: a byte equal to '"' becomes zero after XOR, found with the has-zero trick).
inline const char* find_quote(const char* p, const char* end) {
    constexpr std::uint64_t kOnes = 0x0101010101010101ull, kHighs = 0x8080808080808080ull, kQuotes = kOnes * '"';
    while (end - p >= 8) {
        std::uint64_t w;
        std::memcpy(&w, p, 8);
        const std::uint64_t x = w ^ kQuotes;
        const std::uint64_t hit = (x - kOnes) & ~x & kHighs;
        if (hit) return p + (std::countr_zero(hit) >> 3);
        p += 8;
    }
    while (p != end && *p != '"') ++p;
    return p;
}

// `"decimal"` at p (no escapes) converted with `div`; advances p past the closing quote.
// `begin` is the start of the message (bytes from there on may be read).
inline bool quoted_number(const char*& p, const char* begin, const char* end, const ExactDivider& div, std::int64_t& out) {
    if (p == end || *p != '"') return false;
    const char* q = find_quote(p + 1, end);
    if (q == end) return false;
    std::int64_t v;
    if (!parse_e8_fixed(std::string_view(p + 1, static_cast<std::size_t>(q - p - 1)), begin, v) || !div.exact(v, out))
        return false;
    p = q + 1;
    return true;
}

using cpeed::detail::digits8;
using cpeed::detail::non_digits;

// `"ddd.dddddddd"` (1-7 integer digits, exactly 8 decimals) at p, the way Binance prints
// every number: found, validated and converted with three 8-byte loads and no loop. Any
// other shape goes to quoted_number. Advances p past the closing quote.
inline bool quoted_e8(const char*& p, const char* begin, const char* end, const ExactDivider& div, std::int64_t& out) {
    if (end - p >= 18 && *p == '"') {
        const char* s = p + 1;
        std::uint64_t w;
        std::memcpy(&w, s, 8);
        const std::uint64_t nd = non_digits(w);
        const int k = nd ? std::countr_zero(nd) >> 3 : 8;  // integer digits
        if (k > 0 && k < 8 && s[k] == '.' && s[k + 9] == '"') {
            std::uint64_t f;
            std::memcpy(&f, s + k + 1, 8);
            if (non_digits(f) == 0) {
                // Move the k integer digits to the top bytes and fill below with '0'.
                const std::uint64_t whole = digits8((w << (8 * (8 - k))) | (0x3030303030303030ull >> (8 * k)));
                const std::uint64_t v = whole * static_cast<std::uint64_t>(kDecimalOne) + digits8(f);
                if (!div.exact(static_cast<std::int64_t>(v), out)) return false;
                p = s + k + 10;
                return true;
            }
        }
    }
    return quoted_number(p, begin, end, div, out);
}

// Fast path for Binance's level arrays exactly as it sends them: [["p","q"],...] with no
// whitespace and no extra fields. Gives up (false) at the first byte that does not fit
// that shape; the caller then parses the same array with the general reader, so any
// input gets the same result either way, only slower.
inline bool levels_at(const char*& p, const char* begin, const char* end, const ExactDivider& tick,
                      const ExactDivider& step, std::vector<Level>& out) {
    out.clear();
    if (p == end || *p != '[') return false;
    ++p;
    if (p != end && *p == ']') {
        ++p;
        return true;
    }
    for (;;) {
        Level l;
        if (p == end || *p != '[') return false;
        ++p;
        if (!quoted_e8(p, begin, end, tick, l.price)) return false;
        if (p == end || *p != ',') return false;
        ++p;
        if (!quoted_e8(p, begin, end, step, l.qty)) return false;
        if (p == end || *p != ']') return false;
        ++p;
        out.push_back(l);
        if (p == end) return false;
        if (*p == ']') {
            ++p;
            return true;
        }
        if (*p != ',') return false;
        ++p;
    }
}

inline bool levels_fast(JsonReader& r, const ExactDivider& tick, const ExactDivider& step, std::vector<Level>& out) {
    const char* p = r.cursor();
    if (!levels_at(p, r.begin(), r.end(), tick, step, out)) return false;
    r.advance_to(p);
    return true;
}

// Pieces of the exact message layouts (no whitespace, keys in Binance's order).
inline bool lit(const char*& p, const char* end, std::string_view s) {
    if (static_cast<std::size_t>(end - p) < s.size() || std::memcmp(p, s.data(), s.size()) != 0) return false;
    p += s.size();
    return true;
}
inline bool uint_at(const char*& p, const char* end, std::uint64_t& v) {  // 1-19 digits
    const char* s = p;
    v = 0;
    while (p != end && static_cast<unsigned>(*p - '0') < 10) {
        if (p - s == 19) return false;
        v = v * 10 + static_cast<unsigned>(*p - '0');
        ++p;
    }
    return p != s;
}
inline bool plain_string_at(const char*& p, const char* end) {  // "..." without escapes
    if (p == end || *p != '"') return false;
    const char* q = find_quote(p + 1, end);
    if (q == end || std::memchr(p + 1, '\\', static_cast<std::size_t>(q - p - 1))) return false;
    p = q + 1;
    return true;
}
inline bool bool_at(const char*& p, const char* end, bool& b) {
    if (lit(p, end, "true")) return b = true, true;
    if (lit(p, end, "false")) return b = false, true;
    return false;
}

inline bool levels(JsonReader& r, const Scale& sc, std::vector<Level>& out) {
    {
        JsonReader probe = r;
        if (levels_fast(probe, sc.tick_divider(), sc.step_divider(), out)) {
            r = probe;
            return true;
        }
    }
    out.clear();
    if (!r.begin_array()) return false;
    while (r.next_element()) {
        std::string_view p, q;
        if (!r.begin_array() || !r.next_element() || !r.string(p) || !r.next_element() || !r.string(q))
            return false;
        while (r.next_element())  // tolerate extra fields
            if (!r.skip()) return false;
        Level l;
        if (!sc.price(p, l.price) || !sc.qty(q, l.qty)) return false;
        out.push_back(l);
    }
    return r.ok();
}

inline bool millis(JsonReader& r, Nanos& out) {
    std::uint64_t ms;
    if (!r.unsigned_integer(ms)) return false;
    out = ms * 1'000'000;
    return true;
}
}  // namespace detail

// Combined-stream wrapper: {"stream":"btcusdt@depth@100ms","data":{...}}.
inline bool parse_envelope(std::string_view msg, std::string_view& stream, std::string_view& data) {
    JsonReader r(msg);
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

// The depth update exactly as Binance lays it out, parsed in one pass with no general
// JSON machinery. `consumed` gets the length parsed (the caller checks nothing follows).
// False means "not in that layout", never "invalid": the general parser decides those.
inline bool parse_depth_update_exact(std::string_view json, const Scale& sc, DepthUpdate& u, std::size_t& consumed) {
    const char* p = json.data();
    const char* const begin = p;
    const char* const end = p + json.size();
    std::uint64_t e_ms, first, last;
    using namespace detail;
    if (!lit(p, end, R"({"e":"depthUpdate","E":)") || !uint_at(p, end, e_ms) || !lit(p, end, R"(,"s":)") ||
        !plain_string_at(p, end) || !lit(p, end, R"(,"U":)") || !uint_at(p, end, first) || !lit(p, end, R"(,"u":)") ||
        !uint_at(p, end, last) || !lit(p, end, R"(,"b":)") ||
        !levels_at(p, begin, end, sc.tick_divider(), sc.step_divider(), u.bids) || !lit(p, end, R"(,"a":)") ||
        !levels_at(p, begin, end, sc.tick_divider(), sc.step_divider(), u.asks) || !lit(p, end, "}") || first > last)
        return false;
    u.first_id = first;
    u.last_id = last;
    u.event_ns = e_ms * 1'000'000;
    consumed = static_cast<std::size_t>(p - begin);
    return true;
}

inline bool parse_depth_update(std::string_view json, const Scale& sc, DepthUpdate& u) {
    std::size_t used;
    if (parse_depth_update_exact(json, sc, u, used)) return true;
    JsonReader r(json);
    bool have_first = false, have_last = false;
    u.bids.clear();
    u.asks.clear();
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        if (key == "U") good = have_first = r.unsigned_integer(u.first_id);
        else if (key == "u") good = have_last = r.unsigned_integer(u.last_id);
        else if (key == "E") good = detail::millis(r, u.event_ns);
        else if (key == "b") good = detail::levels(r, sc, u.bids);
        else if (key == "a") good = detail::levels(r, sc, u.asks);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_first && have_last && u.first_id <= u.last_id;
}

// The trade message exactly as Binance lays it out (see parse_depth_update_exact).
inline bool parse_trade_exact(std::string_view json, const Scale& sc, Trade& t, std::size_t& consumed) {
    const char* p = json.data();
    const char* const begin = p;
    const char* const end = p + json.size();
    std::uint64_t e_ms, id, t_ms;
    Price price;
    Qty qty;
    bool maker, best_match;
    using namespace detail;
    if (!lit(p, end, R"({"e":"trade","E":)") || !uint_at(p, end, e_ms) || !lit(p, end, R"(,"s":)") || !plain_string_at(p, end) ||
        !lit(p, end, R"(,"t":)") || !uint_at(p, end, id) || !lit(p, end, R"(,"p":)") ||
        !quoted_e8(p, begin, end, sc.tick_divider(), price) || !lit(p, end, R"(,"q":)") ||
        !quoted_e8(p, begin, end, sc.step_divider(), qty) || !lit(p, end, R"(,"T":)") || !uint_at(p, end, t_ms) ||
        !lit(p, end, R"(,"m":)") || !bool_at(p, end, maker) || !lit(p, end, R"(,"M":)") || !bool_at(p, end, best_match) ||
        !lit(p, end, "}"))
        return false;
    t.id = id;
    t.price = price;
    t.qty = qty;
    t.buyer_is_maker = maker;
    t.event_ns = e_ms * 1'000'000;
    t.trade_ns = t_ms * 1'000'000;
    consumed = static_cast<std::size_t>(p - begin);
    return true;
}

inline bool parse_trade(std::string_view json, const Scale& sc, Trade& t) {
    std::size_t used;
    if (parse_trade_exact(json, sc, t, used)) return true;
    JsonReader r(json);
    bool have_p = false, have_q = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        std::string_view s;
        if (key == "t") good = r.unsigned_integer(t.id);
        else if (key == "p") good = have_p = r.string(s) && sc.price(s, t.price);
        else if (key == "q") good = have_q = r.string(s) && sc.qty(s, t.qty);
        else if (key == "m") good = r.boolean(t.buyer_is_maker);
        else if (key == "E") good = detail::millis(r, t.event_ns);
        else if (key == "T") good = detail::millis(r, t.trade_ns);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_p && have_q;
}

// GET /api/v3/depth response.
inline bool parse_snapshot(std::string_view json, const Scale& sc, Snapshot& s) {
    JsonReader r(json);
    bool have_id = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        if (key == "lastUpdateId") good = have_id = r.unsigned_integer(s.last_update_id);
        else if (key == "bids") good = detail::levels(r, sc, s.bids);
        else if (key == "asks") good = detail::levels(r, sc, s.asks);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_id;
}

// GET /api/v3/exchangeInfo?symbol=X response; finds `symbol` (upper case).
inline bool parse_exchange_info(std::string_view json, std::string_view symbol, SymbolInfo& out) {
    JsonReader r(json);
    bool found = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        if (key != "symbols") {
            if (!r.skip()) return false;
            continue;
        }
        if (!r.begin_array()) return false;
        while (r.next_element()) {
            SymbolInfo info;
            if (!r.begin_object()) return false;
            for (std::string_view k; r.next_key(k);) {
                std::string_view v;
                if (k == "symbol" || k == "baseAsset" || k == "quoteAsset") {
                    if (!r.string(v)) return false;
                    (k == "symbol" ? info.symbol : k == "baseAsset" ? info.base_asset : info.quote_asset) = v;
                } else if (k == "filters") {
                    if (!r.begin_array()) return false;
                    while (r.next_element()) {
                        std::string_view type, tick, step;
                        if (!r.begin_object()) return false;
                        for (std::string_view fk; r.next_key(fk);) {
                            if (fk == "filterType") { if (!r.string(type)) return false; }
                            else if (fk == "tickSize") { if (!r.string(tick)) return false; }
                            else if (fk == "stepSize") { if (!r.string(step)) return false; }
                            else if (!r.skip()) return false;
                        }
                        if (type == "PRICE_FILTER" && !parse_e8(tick, info.tick_e8)) return false;
                        if (type == "LOT_SIZE" && !parse_e8(step, info.step_e8)) return false;
                    }
                } else if (!r.skip()) {
                    return false;
                }
            }
            if (info.symbol == symbol && info.tick_e8 > 0 && info.step_e8 > 0) {
                out = info;
                found = true;
            }
        }
    }
    return r.ok() && found;
}

// GET /api/v3/ticker/price?symbol=X response: {"symbol":"BTCUSDT","price":"97000.01"}.
inline bool parse_ticker_price(std::string_view json, std::int64_t& price_e8) {
    JsonReader r(json);
    bool found = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        std::string_view v;
        if (key == "price") found = r.string(v) && parse_e8(v, price_e8);
        else if (!r.skip()) return false;
    }
    return r.ok() && found && price_e8 > 0;
}

}  // namespace cpeed::binance

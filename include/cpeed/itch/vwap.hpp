#pragma once
// Volume-weighted average price per symbol, hour by hour and running through the day, from
// an ITCH 5.0 feed: a MarketBooks listener (MarketBooks<HourlyVwap>), so executions against
// displayed orders (E) take their price from the order book, as they must.
//
// What counts is what NASDAQ marks as a print: executions (E), executions with price (C)
// only when printable, trades against non-displayed orders (P), and crosses (Q: the
// opening, closing, halt and IPO auctions; excluded with crosses = false). A broken trade
// (B) takes its print back out of the hour it was in: every print is kept as a 24-byte
// record (match number, locate, hour, price, shares), so a break costs a binary search
// (matches arrive in increasing order on NASDAQ; if they ever do not, a scan).
//
// Sums are exact: notional in 128-bit integers of price units (1/10,000 dollar) x shares.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "book.hpp"

namespace cpeed::itch {

__extension__ using Uint128 = unsigned __int128;  // GCC and Clang

class HourlyVwap {
public:
    static constexpr int kHours = 24;
    struct Cell {
        Uint128 notional = 0;  // price units x shares
        std::uint64_t volume = 0, prints = 0;
    };
    struct Stats {
        std::uint64_t prints = 0, shares = 0, crosses_skipped = 0, broken = 0, broken_unknown = 0;
    };

    HourlyVwap() : HourlyVwap(true) {}  // not explicit: MarketBooks default-initialises its listener with {}
    explicit HourlyVwap(bool crosses) : crosses_(crosses), slot_(65536, -1) {}
    void include_crosses(bool on) { crosses_ = on; }

    // MarketBooks listener interface
    void on_top(std::uint16_t, const Book&, std::uint64_t) {}
    void on_trade(std::uint16_t, const Book&, std::uint32_t, std::uint64_t, char, std::uint64_t) {}

    void on_print(const Print& p) {
        if (p.type == 'Q' && !crosses_) {
            ++stats_.crosses_skipped;
            return;
        }
        const int h = hour(p.timestamp);
        Cell& c = cell(p.locate, h);
        c.notional += static_cast<Uint128>(p.price) * p.shares;
        c.volume += p.shares;
        ++c.prints;
        ++stats_.prints;
        stats_.shares += p.shares;
        if (!records_.empty() && p.match <= records_.back().match) sorted_ = false;
        records_.push_back({p.match, p.price, static_cast<std::uint32_t>(std::min<std::uint64_t>(p.shares, ~0u)), p.locate,
                            static_cast<std::uint8_t>(h)});
    }

    void on_broken(std::uint64_t match, std::uint64_t) {
        Record* r = nullptr;
        if (sorted_) {
            const auto it = std::lower_bound(records_.begin(), records_.end(), match,
                                             [](const Record& a, std::uint64_t m) { return a.match < m; });
            if (it != records_.end() && it->match == match) r = &*it;
        } else {
            for (auto& x : records_)
                if (x.match == match) {
                    r = &x;
                    break;
                }
        }
        if (!r || r->shares == 0) {
            ++stats_.broken_unknown;  // not a print we counted (or already broken)
            return;
        }
        Cell& c = cell(r->locate, r->hour);
        c.notional -= static_cast<Uint128>(r->price) * r->shares;
        c.volume -= r->shares;
        --c.prints;
        stats_.shares -= r->shares;
        --stats_.prints;
        r->shares = 0;
        ++stats_.broken;
    }

    const Stats& stats() const { return stats_; }
    std::size_t memory_bytes() const { return records_.capacity() * sizeof(Record) + cells_.capacity() * sizeof(Hours); }
    // The hours of a symbol (null if it never traded).
    const std::array<Cell, kHours>* hours(std::uint16_t locate) const {
        return slot_[locate] < 0 ? nullptr : &cells_[static_cast<std::size_t>(slot_[locate])].h;
    }

    // symbol,hour,prints,volume,vwap,day_volume,day_vwap: one row per symbol and hour with
    // prints; day_* run from the open to the end of that hour. Prices in dollars.
    template <class Books>
    std::size_t write_csv(std::FILE* f, const Books& books) const {
        std::fputs("symbol,hour,prints,volume,vwap,day_volume,day_vwap\n", f);
        std::vector<std::pair<std::string, std::uint16_t>> syms;
        for (std::size_t loc = 0; loc < slot_.size(); ++loc)
            if (slot_[loc] >= 0)
                syms.emplace_back(std::string(trim(books.book(static_cast<std::uint16_t>(loc)).symbol)), static_cast<std::uint16_t>(loc));
        std::sort(syms.begin(), syms.end());
        std::size_t rows = 0;
        for (const auto& [sym, loc] : syms) {
            Uint128 run_n = 0;
            std::uint64_t run_v = 0;
            for (int h = 0; h < kHours; ++h) {
                const Cell& c = (*hours(loc))[static_cast<std::size_t>(h)];
                run_n += c.notional;
                run_v += c.volume;
                if (!c.prints) continue;
                std::fprintf(f, "%s,%02d:00,%llu,%llu,%s,%llu,%s\n", sym.c_str(), h, static_cast<unsigned long long>(c.prints),
                             static_cast<unsigned long long>(c.volume), dollars(c.notional, c.volume).c_str(),
                             static_cast<unsigned long long>(run_v), dollars(run_n, run_v).c_str());
                ++rows;
            }
        }
        return rows;
    }

    // notional / volume in dollars, rounded to 1/10,000 (exact integer arithmetic).
    static std::string dollars(Uint128 notional, std::uint64_t volume) {
        if (!volume) return "";
        const Uint128 v = volume;
        const auto units = static_cast<std::uint64_t>((notional + v / 2) / v);  // price units, rounded
        char buf[32];
        std::snprintf(buf, sizeof buf, "%llu.%04llu", static_cast<unsigned long long>(units / 10'000),
                      static_cast<unsigned long long>(units % 10'000));
        return buf;
    }

private:
    struct Record {
        std::uint64_t match;
        std::uint32_t price, shares;
        std::uint16_t locate;
        std::uint8_t hour;
    };
    static_assert(sizeof(Record) == 24);
    struct Hours {
        std::array<Cell, kHours> h{};
    };

    static int hour(std::uint64_t ts) { return static_cast<int>(std::min<std::uint64_t>(ts / 3'600'000'000'000ull, kHours - 1)); }
    Cell& cell(std::uint16_t loc, int h) {
        if (slot_[loc] < 0) {
            slot_[loc] = static_cast<std::int32_t>(cells_.size());
            cells_.emplace_back();
        }
        return cells_[static_cast<std::size_t>(slot_[loc])].h[static_cast<std::size_t>(h)];
    }

    bool crosses_;
    bool sorted_ = true;
    std::vector<std::int32_t> slot_;  // locate -> index in cells_, -1 if no prints yet
    std::vector<Hours> cells_;
    std::vector<Record> records_;
    Stats stats_{};
};

}  // namespace cpeed::itch

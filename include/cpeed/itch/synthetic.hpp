#pragma once
// A synthetic but protocol-valid ITCH 5.0 day, for tests and for benchmarking where the
// real NASDAQ files are not at hand. Activity is skewed across symbols (a few symbols
// carry most messages, as in the real feed), adds cluster near the touch, and the
// message mix is close to a real day: ~45% adds, ~40% deletes, ~6% replaces, ~5%
// executions, ~3% partial cancels, ~1% non-displayed trades.
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>
#include "parser.hpp"

namespace cpeed::itch {

struct SyntheticConfig {
    std::size_t messages = 1'000'000;
    std::uint16_t symbols = 500;
    std::uint64_t seed = 1;
    bool attributed_adds = true;  // emit some 'F' adds
};

class SyntheticDay {
public:
    explicit SyntheticDay(SyntheticConfig cfg) : cfg_(cfg), rng_(cfg.seed), syms_(cfg.symbols) {}

    // The whole day in BinaryFILE framing (2-byte big-endian length before each message).
    std::vector<std::byte> generate() {
        out_.clear();
        out_.reserve(cfg_.messages * 36);
        system_event('O');
        for (std::uint16_t i = 0; i < cfg_.symbols; ++i) {
            Sym& s = syms_[i];
            s.mid = 100'000 + static_cast<std::uint32_t>(rng_() % 4'000'000);  // $10 - $410
            s.mid -= s.mid % kTick;
            StockDirectory d{};
            d.locate = static_cast<std::uint16_t>(i + 1);
            d.timestamp = ts_;
            d.stock = make_symbol("S" + std::to_string(i));
            d.market_category = 'Q';
            d.financial_status = 'N';
            d.round_lot_size = 100;
            d.round_lots_only = 'N';
            d.issue_classification = 'C';
            d.issue_subtype = {'Z', ' '};
            d.authenticity = 'P';
            d.short_sale_threshold = 'N';
            d.ipo_flag = 'N';
            d.luld_tier = '1';
            d.etp_flag = 'N';
            d.inverse = 'N';
            emit(d);
        }
        system_event('S');
        system_event('Q');
        while (count_ < cfg_.messages - 3) step();
        system_event('M');
        system_event('E');
        system_event('C');
        return std::move(out_);
    }

    std::size_t message_count() const { return count_; }

private:
    static constexpr std::uint32_t kTick = 100;  // $0.01 in ITCH price units

    struct Live {
        std::uint64_t ref;
        std::uint32_t price, shares;
        bool sell;
    };
    struct Sym {
        std::uint32_t mid{};
        std::vector<Live> live;
    };

    template <class M>
    void emit(const M& m) {
        std::byte buf[2 + kMaxMessage];
        const std::size_t n = write_framed(m, buf);
        out_.insert(out_.end(), buf, buf + n);
        ++count_;
    }

    void system_event(char c) {
        SystemEvent e{};
        e.timestamp = ts_;
        e.event = c;
        emit(e);
    }

    std::uint16_t pick_symbol() {
        // Skewed: index = n * u^3, so low indices carry most of the activity.
        const double u = std::uniform_real_distribution<double>(0, 1)(rng_);
        return static_cast<std::uint16_t>(static_cast<double>(cfg_.symbols) * u * u * u);
    }

    std::uint32_t pick_price(const Sym& s, bool sell) {
        std::geometric_distribution<int> away(0.35);
        const std::uint32_t d = static_cast<std::uint32_t>(1 + away(rng_)) * kTick;
        return sell ? s.mid + d : s.mid - d;
    }

    std::uint32_t pick_shares() {
        const auto r = rng_() % 10;
        if (r < 6) return 100;
        if (r < 9) return static_cast<std::uint32_t>(100 * (1 + rng_() % 10));
        return static_cast<std::uint32_t>(1 + rng_() % 99);  // odd lot
    }

    void step() {
        ts_ += 1 + rng_() % 2000;
        const std::uint16_t i = pick_symbol();
        Sym& s = syms_[i];
        const std::uint16_t loc = static_cast<std::uint16_t>(i + 1);
        const auto r = rng_() % 1000;
        if (s.live.size() < 8 || r < 450) return add(s, loc);
        const std::size_t k = rng_() % s.live.size();
        Live& o = s.live[k];
        if (r < 850) {
            OrderDelete d{};
            d.locate = loc;
            d.timestamp = ts_;
            d.ref = o.ref;
            emit(d);
            drop(s, k);
        } else if (r < 910) {
            OrderReplace u{};
            u.locate = loc;
            u.timestamp = ts_;
            u.old_ref = o.ref;
            u.new_ref = next_ref_++;
            u.shares = pick_shares();
            u.price = pick_price(s, o.sell);
            emit(u);
            o = {u.new_ref, u.price, u.shares, o.sell};
        } else if (r < 960) {
            const std::uint32_t q = 1 + static_cast<std::uint32_t>(rng_() % o.shares);
            if (r < 950) {
                OrderExecuted e{};
                e.locate = loc;
                e.timestamp = ts_;
                e.ref = o.ref;
                e.shares = q;
                e.match = match_++;
                emit(e);
            } else {
                OrderExecutedWithPrice c{};
                c.locate = loc;
                c.timestamp = ts_;
                c.ref = o.ref;
                c.shares = q;
                c.match = match_++;
                c.printable = 'Y';
                c.price = o.price;
                emit(c);
            }
            o.shares -= q;
            if (o.shares == 0) drop(s, k);
        } else if (r < 990) {
            if (o.shares < 2) return;
            OrderCancel x{};
            x.locate = loc;
            x.timestamp = ts_;
            x.ref = o.ref;
            x.shares = 1 + static_cast<std::uint32_t>(rng_() % (o.shares - 1));
            emit(x);
            o.shares -= x.shares;
        } else {
            Trade p{};
            p.locate = loc;
            p.timestamp = ts_;
            p.side = rng_() % 2 ? 'B' : 'S';
            p.shares = pick_shares();
            p.stock = make_symbol("S" + std::to_string(i));
            p.price = s.mid;
            p.match = match_++;
            emit(p);
        }
    }

    void add(Sym& s, std::uint16_t loc) {
        AddOrder a{};
        a.locate = loc;
        a.timestamp = ts_;
        a.ref = next_ref_++;
        a.side = rng_() % 2 ? 'S' : 'B';
        a.shares = pick_shares();
        a.stock = make_symbol("S" + std::to_string(loc - 1));
        a.price = pick_price(s, a.side == 'S');
        a.attributed = cfg_.attributed_adds && rng_() % 20 == 0;
        if (a.attributed) a.mpid = {'M', 'P', 'I', 'D'};
        emit(a);
        s.live.push_back({a.ref, a.price, a.shares, a.side == 'S'});
    }

    static void drop(Sym& s, std::size_t k) {
        s.live[k] = s.live.back();
        s.live.pop_back();
    }

    SyntheticConfig cfg_;
    std::mt19937_64 rng_;
    std::vector<Sym> syms_;
    std::vector<std::byte> out_;
    std::size_t count_{0};
    std::uint64_t ts_{4ull * 3600 * 1'000'000'000};  // 04:00
    std::uint64_t next_ref_{1000};
    std::uint64_t match_{1};
};

}  // namespace cpeed::itch

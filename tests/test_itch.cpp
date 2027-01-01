// ITCH 5.0: encode/decode of every message type, framing across buffer boundaries, and
// the full-market books against a simple reference model on a synthetic day.
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>
#include "cpeed/itch/book.hpp"
#include "cpeed/itch/parser.hpp"
#include "cpeed/itch/synthetic.hpp"
#include "cpeed/itch/vwap.hpp"

using namespace cpeed;
using namespace cpeed::itch;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

struct Recorder {
    std::vector<char> types;
    AddOrder add{};
    OrderReplace replace{};
    Noii noii{};
    StockDirectory dir{};
    CrossTrade cross{};
    void on(const AddOrder& m) { types.push_back(m.attributed ? 'F' : 'A'); add = m; }
    void on(const OrderReplace& m) { types.push_back('U'); replace = m; }
    void on(const Noii& m) { types.push_back('I'); noii = m; }
    void on(const StockDirectory& m) { types.push_back('R'); dir = m; }
    void on(const CrossTrade& m) { types.push_back('Q'); cross = m; }
};

template <class M>
std::vector<std::byte> frame(const M& m) {
    std::vector<std::byte> b(2 + kMaxMessage);
    b.resize(write_framed(m, b.data()));
    return b;
}

void test_roundtrip() {
    // Every type encodes to its specified length.
    CHECK(SystemEvent{}.encode(std::vector<std::byte>(64).data()) == 12);
    std::byte buf[64];
    CHECK(StockDirectory{}.encode(buf) == 39);
    CHECK(StockTradingAction{}.encode(buf) == 25);
    CHECK(RegShoRestriction{}.encode(buf) == 20);
    CHECK(MarketParticipantPosition{}.encode(buf) == 26);
    CHECK(MwcbDeclineLevel{}.encode(buf) == 35);
    CHECK(MwcbStatus{}.encode(buf) == 12);
    CHECK(IpoQuotingPeriod{}.encode(buf) == 28);
    CHECK(LuldAuctionCollar{}.encode(buf) == 35);
    CHECK(OperationalHalt{}.encode(buf) == 21);
    CHECK(AddOrder{}.encode(buf) == 36);
    AddOrder f{};
    f.attributed = true;
    CHECK(f.encode(buf) == 40 && static_cast<char>(buf[0]) == 'F');
    CHECK(OrderExecuted{}.encode(buf) == 31);
    CHECK(OrderExecutedWithPrice{}.encode(buf) == 36);
    CHECK(OrderCancel{}.encode(buf) == 23);
    CHECK(OrderDelete{}.encode(buf) == 19);
    CHECK(OrderReplace{}.encode(buf) == 35);
    CHECK(Trade{}.encode(buf) == 44);
    CHECK(CrossTrade{}.encode(buf) == 40);
    CHECK(BrokenTrade{}.encode(buf) == 19);
    CHECK(Noii{}.encode(buf) == 50);
    CHECK(Rpii{}.encode(buf) == 20);
    CHECK(DirectListingPriceDiscovery{}.encode(buf) == 48);
    for (char t : {'S', 'R', 'H', 'Y', 'L', 'V', 'W', 'K', 'J', 'h', 'A', 'F', 'E', 'C', 'X', 'D', 'U', 'P', 'Q', 'B', 'I', 'N', 'O'})
        CHECK(kLengths[static_cast<unsigned char>(t)] != 0);

    // Field values survive encode -> decode, including 48-bit timestamps and the
    // big-endian byte order on the wire.
    AddOrder a{};
    a.locate = 0x1234;
    a.tracking = 7;
    a.timestamp = 0x0000'BEEF'CAFE'0001ull;
    a.ref = 0x0102030405060708ull;
    a.side = 'S';
    a.shares = 300;
    a.stock = make_symbol("AAPL");
    a.price = 1'654'500;  // $165.45
    a.attributed = true;
    a.mpid = {'G', 'S', 'C', 'O'};
    auto fa = frame(a);
    CHECK(fa.size() == 42);
    CHECK(fa[0] == std::byte{0} && fa[1] == std::byte{40});
    CHECK(fa[3] == std::byte{0x12} && fa[4] == std::byte{0x34});  // locate, big-endian
    Recorder r;
    CHECK(dispatch(fa.data() + 2, 40, r) == Result::Ok);
    CHECK(r.add.locate == 0x1234 && r.add.tracking == 7 && r.add.timestamp == a.timestamp);
    CHECK(r.add.ref == a.ref && r.add.side == 'S' && r.add.shares == 300 && r.add.price == 1'654'500);
    CHECK(trim(r.add.stock) == "AAPL" && r.add.attributed && r.add.mpid[3] == 'O');

    OrderReplace u{};
    u.old_ref = 5;
    u.new_ref = 9;
    u.shares = 11;
    u.price = 22;
    auto fu = frame(u);
    CHECK(dispatch(fu.data() + 2, fu.size() - 2, r) == Result::Ok);
    CHECK(r.replace.old_ref == 5 && r.replace.new_ref == 9 && r.replace.shares == 11 && r.replace.price == 22);

    Noii n{};
    n.paired = 1ull << 40;
    n.imbalance = 77;
    n.direction = 'B';
    n.stock = make_symbol("QQQ");
    n.far_price = 1;
    n.near_price = 2;
    n.reference_price = 3;
    n.cross_type = 'C';
    n.price_variation = 'L';
    auto fn = frame(n);
    CHECK(dispatch(fn.data() + 2, fn.size() - 2, r) == Result::Ok);
    CHECK(r.noii.paired == (1ull << 40) && r.noii.reference_price == 3 && r.noii.price_variation == 'L' &&
          trim(r.noii.stock) == "QQQ");

    CrossTrade q{};
    q.shares = 5'000'000'000ull;  // 8-byte share count
    q.price = 100;
    q.cross_type = 'O';
    auto fq = frame(q);
    CHECK(dispatch(fq.data() + 2, fq.size() - 2, r) == Result::Ok && r.cross.shares == 5'000'000'000ull);

    // Truncated and unknown messages are reported, not read past their end.
    CHECK(dispatch(fa.data() + 2, 35, r) == Result::Truncated);
    CHECK(dispatch(fa.data() + 2, 36, r) == Result::Truncated);  // 'F' needs 40
    std::byte unknown[4] = {std::byte{'z'}};
    CHECK(dispatch(unknown, 4, r) == Result::Unknown);
    CHECK(dispatch(unknown, 0, r) == Result::Truncated);
}

// Reference model: maps everywhere, no cleverness.
struct Model {
    struct O {
        std::uint16_t loc;
        bool sell;
        std::uint32_t price, shares;
    };
    std::unordered_map<std::uint64_t, O> orders;
    std::map<std::uint16_t, std::map<std::uint32_t, std::uint64_t>> bids, asks;
    void add(std::uint64_t ref, std::uint16_t loc, bool sell, std::uint32_t price, std::uint32_t shares) {
        orders[ref] = {loc, sell, price, shares};
        (sell ? asks : bids)[loc][price] += shares;
    }
    void reduce(std::uint64_t ref, std::uint32_t by) {
        auto it = orders.find(ref);
        if (it == orders.end()) return;
        O& o = it->second;
        by = std::min(by, o.shares);
        auto& side = (o.sell ? asks : bids)[o.loc];
        side[o.price] -= by;
        if (side[o.price] == 0) side.erase(o.price);
        o.shares -= by;
        if (o.shares == 0) orders.erase(it);
    }
    void on(const AddOrder& m) { add(m.ref, m.locate, m.side == 'S', m.price, m.shares); }
    void on(const OrderExecuted& m) { reduce(m.ref, m.shares); }
    void on(const OrderExecutedWithPrice& m) { reduce(m.ref, m.shares); }
    void on(const OrderCancel& m) { reduce(m.ref, m.shares); }
    void on(const OrderDelete& m) { reduce(m.ref, ~0u); }
    void on(const OrderReplace& m) {
        auto it = orders.find(m.old_ref);
        if (it == orders.end()) return;
        const O o = it->second;
        reduce(m.old_ref, ~0u);
        add(m.new_ref, o.loc, o.sell, m.price, m.shares);
    }
};

template <class B>
bool same_books(const B& books, const Model& model, std::uint16_t symbols) {
    for (std::uint16_t loc = 1; loc <= symbols; ++loc) {
        const Book& b = books.book(loc);
        auto check = [&](const auto& ladder, const auto& levels, bool bid) {
            if (ladder.depth() != levels.size()) return false;
            std::size_t k = 0;
            auto cmp = [&](auto it) {
                const Level& l = ladder.level(k++);
                return l.price == it->first && l.shares == it->second;
            };
            if (bid) {
                for (auto it = levels.rbegin(); it != levels.rend(); ++it)
                    if (!cmp(it)) return false;
            } else {
                for (auto it = levels.begin(); it != levels.end(); ++it)
                    if (!cmp(it)) return false;
            }
            return true;
        };
        static const std::map<std::uint32_t, std::uint64_t> empty;
        auto bi = model.bids.find(loc);
        auto ai = model.asks.find(loc);
        if (!check(b.bids, bi == model.bids.end() ? empty : bi->second, true)) return false;
        if (!check(b.asks, ai == model.asks.end() ? empty : ai->second, false)) return false;
    }
    return true;
}

void test_books_against_model() {
    SyntheticConfig cfg;
    cfg.messages = 400'000;
    cfg.symbols = 60;
    cfg.seed = 11;
    SyntheticDay day(cfg);
    const std::vector<std::byte> data = day.generate();
    // Small table so the test also exercises growth (rehash) mid-stream.
    MarketBooks<> books(256, sys::PageMode::Small);
    Model model;
    std::mt19937_64 rng(5);
    // Feed in random-sized chunks to exercise frames split across buffer boundaries.
    std::vector<std::byte> carry;
    std::size_t off = 0, msgs = 0, checks = 0;
    bool consistent = true;
    while (off < data.size()) {
        const std::size_t n = std::min<std::size_t>(data.size() - off, 1 + rng() % 4096);
        carry.insert(carry.end(), data.begin() + static_cast<std::ptrdiff_t>(off),
                     data.begin() + static_cast<std::ptrdiff_t>(off + n));
        off += n;
        FrameCursor cur(carry.data(), carry.size());
        const std::byte* m;
        std::size_t len;
        while (cur.next(m, len)) {
            CHECK(dispatch(m, len, books) == Result::Ok);
            dispatch(m, len, model);
            if (++msgs % 20'000 == 0) {
                ++checks;
                consistent = consistent && same_books(books, model, cfg.symbols);
            }
        }
        carry.erase(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(cur.consumed()));
    }
    CHECK(carry.empty());
    CHECK(msgs == day.message_count());
    CHECK(checks >= 19);
    CHECK(consistent);
    CHECK(same_books(books, model, cfg.symbols));
    CHECK(books.orders().size() == model.orders.size());
    CHECK(books.orders().rehashes() > 0);
    const BookStats& s = books.stats();
    CHECK(s.unknown_ref == 0 && s.duplicate_ref == 0 && s.missing_level == 0 && s.over_execution == 0);
    CHECK(s.crossed_updates == 0);
    CHECK(s.symbols == cfg.symbols);
    CHECK(trim(books.book(books.locate_of("S7")).symbol) == "S7");
    // Every live order in the table is consistent with the model.
    std::size_t agree = 0;
    books.orders().for_each([&](const OrderTable::Slot& o) {
        auto it = model.orders.find(OrderTable::ref(o));
        if (it != model.orders.end() && it->second.shares == o.shares && it->second.price == o.price &&
            it->second.sell == OrderTable::sell(o) && it->second.loc == OrderTable::locate(o))
            ++agree;
    });
    CHECK(agree == model.orders.size());
}

void test_book_edge_cases() {
    MarketBooks<> b(64, sys::PageMode::Small);
    auto add = [&](std::uint64_t ref, char side, std::uint32_t px, std::uint32_t q) {
        AddOrder a{};
        a.locate = 1;
        a.ref = ref;
        a.side = side;
        a.price = px;
        a.shares = q;
        b.on(a);
    };
    add(1, 'B', 100, 10);
    add(2, 'B', 100, 5);
    add(3, 'B', 90, 7);
    add(4, 'S', 110, 3);
    CHECK(b.book(1).bids.best().price == 100 && b.book(1).bids.best().shares == 15 && b.book(1).bids.best().orders == 2);
    CHECK(b.book(1).bids.depth() == 2 && b.book(1).asks.best().price == 110);
    add(1, 'B', 100, 1);  // duplicate reference
    CHECK(b.stats().duplicate_ref == 1);
    OrderExecuted e{};
    e.ref = 1;
    e.shares = 15;  // more than the order has: clamp and count
    b.on(e);
    CHECK(b.stats().over_execution == 1);
    CHECK(b.book(1).bids.best().shares == 5 && b.book(1).bids.best().orders == 1);
    CHECK(b.book(1).volume == 10);
    OrderDelete d{};
    d.ref = 99;
    b.on(d);
    CHECK(b.stats().unknown_ref == 1);
    OrderReplace u{};
    u.old_ref = 2;
    u.new_ref = 5;
    u.shares = 8;
    u.price = 95;
    b.on(u);  // the 100 level disappears, 95 becomes best
    CHECK(b.book(1).bids.best().price == 95 && b.book(1).bids.best().shares == 8 && b.book(1).bids.depth() == 2);
    // Ask below the bid: crossed (counted, not "fixed": the feed is the authority).
    add(6, 'S', 90, 1);
    CHECK(b.stats().crossed_updates == 1);
    d.ref = 6;
    b.on(d);
    OrderCancel x{};
    x.ref = 3;
    x.shares = 7;  // cancels the whole order
    b.on(x);
    CHECK(b.book(1).bids.depth() == 1 && b.orders().size() == 2);
    CHECK(b.stats().missing_level == 0);
    // Ladder far from the touch uses the binary search path.
    for (std::uint32_t k = 0; k < 100; ++k) add(1000 + k, 'S', 200 + 2 * k, 1);
    add(2000, 'S', 301, 4);
    CHECK(b.book(1).asks.depth() == 102 && b.book(1).asks.level(52).price == 301 && b.book(1).asks.level(52).shares == 4);
    d.ref = 2000;
    b.on(d);
    CHECK(b.book(1).asks.depth() == 101 && b.stats().missing_level == 0);
}

}  // namespace

// References that do not fit the table's 47-bit key are rejected, never confused with an
// empty slot. 2^64 - 1 used to wrap to the empty marker: deleting it removed nothing but
// decremented the live count and reported a book mismatch; adding it made an order no
// lookup could find.
template <class Table>
void check_reference_limits() {
    MarketBooks<NoListener, Table> b(64, sys::PageMode::Small);
    AddOrder a{};
    a.locate = 7;
    a.ref = 5;
    a.side = 'B';
    a.shares = 100;
    a.price = 10'000;
    b.on(a);
    for (std::uint64_t r : std::initializer_list<std::uint64_t>{~0ull, ~0ull - 1, OrderKey::kRefMask, 1ull << 47, 1ull << 63}) {
        OrderDelete d{};
        d.ref = r;
        b.on(d);
        OrderExecuted e{};
        e.ref = r;
        e.shares = 1;
        b.on(e);
        AddOrder x = a;
        x.locate = 0;
        x.ref = r;
        b.on(x);
    }
    CHECK(b.orders().size() == 1);
    CHECK(b.stats().missing_level == 0);
    CHECK(b.stats().unknown_ref == 10 && b.stats().duplicate_ref == 5);
    CHECK(b.book(0).bids.empty() && b.book(7).bids.best().shares == 100);
    // The largest valid reference works like any other.
    AddOrder big = a;
    big.ref = OrderKey::kRefMask - 1;
    b.on(big);
    CHECK(b.orders().size() == 2 && b.book(7).bids.best().shares == 200);
    OrderDelete d{};
    d.ref = big.ref;
    b.on(d);
    CHECK(b.orders().size() == 1 && b.book(7).bids.best().shares == 100);
}

// The direct-mapped table on a stream where orders outlive their slot many times over
// (a 64-slot table, thousands of live orders), with late and duplicate references.
void test_direct_table_laps() {
    MarketBooks<> d(64, sys::PageMode::Small);
    MarketBooks<NoListener, HashOrderTable> h(64, sys::PageMode::Small);
    std::mt19937_64 rng(9);
    std::vector<std::uint64_t> live;
    std::uint64_t next = 1;
    for (int i = 0; i < 200'000; ++i) {
        if (live.empty() || rng() % 3) {
            AddOrder a{};
            a.locate = static_cast<std::uint16_t>(1 + rng() % 4);
            a.ref = rng() % 50 ? next++ : (next > 500 ? next - 1 - rng() % 500 : next);  // some late or repeated
            a.side = rng() & 1 ? 'S' : 'B';
            a.shares = static_cast<std::uint32_t>(1 + rng() % 100);
            a.price = static_cast<std::uint32_t>(1000 + rng() % 20);
            d.on(a);
            h.on(a);
            live.push_back(a.ref);
        } else {
            const std::size_t k = rng() % live.size();
            OrderDelete x{};
            x.ref = live[k];
            live[k] = live.back();
            live.pop_back();
            d.on(x);
            h.on(x);
        }
    }
    CHECK(d.orders().size() == h.orders().size());
    CHECK(d.orders().side().size() > 1000);  // most live orders have lapped the window
    CHECK(d.stats().duplicate_ref == h.stats().duplicate_ref && d.stats().unknown_ref == h.stats().unknown_ref);
    CHECK(d.stats().duplicate_ref > 0 && d.stats().missing_level == 0);
    bool same = true;
    for (std::uint16_t loc = 1; loc <= 4; ++loc) {
        const Book &x = d.book(loc), &y = h.book(loc);
        same = same && x.bids.depth() == y.bids.depth() && x.asks.depth() == y.asks.depth();
        for (std::size_t k = 0; same && k < x.bids.depth(); ++k)
            same = x.bids.level(k).shares == y.bids.level(k).shares && x.bids.level(k).orders == y.bids.level(k).orders;
        for (std::size_t k = 0; same && k < x.asks.depth(); ++k)
            same = x.asks.level(k).shares == y.asks.level(k).shares && x.asks.level(k).orders == y.asks.level(k).orders;
    }
    CHECK(same);
}

// Hourly VWAP: which executions count (E; C only when printable; P; Q unless left out),
// E priced from the book, broken trades taken back out of their hour, exact rounding.
void test_hourly_vwap() {
    for (const bool crosses : {true, false}) {
        MarketBooks<HourlyVwap> b(64, sys::PageMode::Small, HourlyVwap(crosses));
        constexpr std::uint64_t kHour = 3'600'000'000'000ull;
        auto dir = [&](std::uint16_t loc, const char* sym) {
            StockDirectory d{};
            d.locate = loc;
            d.stock = make_symbol(sym);
            b.on(d);
        };
        dir(1, "AAPL");
        dir(2, "MSFT");
        AddOrder a{};
        a.locate = 1;
        a.ref = 1;
        a.side = 'B';
        a.price = 1'000'000;  // $100.00
        a.shares = 300;
        a.timestamp = 9 * kHour + kHour / 2;
        b.on(a);
        OrderExecuted e{};
        e.locate = 1;
        e.ref = 1;
        e.shares = 100;
        e.match = 10;
        e.timestamp = a.timestamp + 1;
        b.on(e);  // 100 at $100.00 (the order's price)
        OrderExecutedWithPrice c{};
        c.locate = 1;
        c.ref = 1;
        c.shares = 50;
        c.match = 11;
        c.price = 1'010'000;
        c.printable = 'N';
        c.timestamp = e.timestamp + 1;
        b.on(c);  // not printable: not in the VWAP
        c.match = 12;
        c.price = 1'020'000;
        c.printable = 'Y';
        b.on(c);  // 50 at $102.00
        Trade p{};
        p.locate = 1;
        p.shares = 200;
        p.price = 990'000;
        p.match = 13;
        p.timestamp = 10 * kHour + 5;
        b.on(p);  // broken below
        CrossTrade q{};
        q.locate = 1;
        q.shares = 1000;
        q.price = 1'005'000;
        q.match = 14;
        q.cross_type = 'C';
        q.timestamp = 10 * kHour + 7;
        b.on(q);
        p.locate = 2;
        p.shares = 10;
        p.price = 200'000;
        p.match = 15;
        p.timestamp = 11 * kHour;
        b.on(p);
        BrokenTrade br{};
        for (std::uint64_t m : {13u, 11u, 999u}) {  // a counted print, one not counted, one unknown
            br.match = m;
            b.on(br);
        }
        std::FILE* f = std::tmpfile();
        b.listener().write_csv(f, b);
        std::fseek(f, 0, SEEK_SET);
        std::string csv;
        for (int ch; (ch = std::fgetc(f)) != EOF;) csv += static_cast<char>(ch);
        std::fclose(f);
        const std::string want = crosses ? "symbol,hour,prints,volume,vwap,day_volume,day_vwap\n"
                                           "AAPL,09:00,2,150,100.6667,150,100.6667\n"
                                           "AAPL,10:00,1,1000,100.5000,1150,100.5217\n"
                                           "MSFT,11:00,1,10,20.0000,10,20.0000\n"
                                         : "symbol,hour,prints,volume,vwap,day_volume,day_vwap\n"
                                           "AAPL,09:00,2,150,100.6667,150,100.6667\n"
                                           "MSFT,11:00,1,10,20.0000,10,20.0000\n";
        CHECK(csv == want);
        if (csv != want) std::printf("%s", csv.c_str());
        const auto& st = b.listener().stats();
        CHECK(st.broken == 1 && st.broken_unknown == 2 && st.prints == (crosses ? 4u : 3u));
        CHECK(st.crosses_skipped == (crosses ? 0u : 1u));
    }
}

int main() {
    test_roundtrip();
    test_hourly_vwap();
    test_book_edge_cases();
    test_books_against_model();
    check_reference_limits<OrderTable>();
    check_reference_limits<HashOrderTable>();
    test_direct_table_laps();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("itch tests passed\n");
    return 0;
}

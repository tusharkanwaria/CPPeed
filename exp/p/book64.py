# Ladders in 16-byte vectors; the hot part of a book in its first cache line, the symbol in the second.
import sys
p=sys.argv[1]
s=open(p).read()
def rep(a,b):
    global s
    assert a in s, a[:70]; s=s.replace(a,b)
rep('''enum class LadderChange''','''// A vector of levels in 16 bytes (std::vector takes 24), so that a book's two ladders
// and its trade counters share one cache line.
class LevelVec {
public:
    LevelVec() = default;
    LevelVec(LevelVec&&) noexcept = default;
    LevelVec& operator=(LevelVec&&) noexcept = default;
    bool empty() const { return size_ == 0; }
    std::size_t size() const { return size_; }
    std::size_t capacity() const { return cap_; }
    Level& operator[](std::size_t i) { return data_[i]; }
    const Level& operator[](std::size_t i) const { return data_[i]; }
    const Level& back() const { return data_[size_ - 1]; }
    void reserve(std::size_t n) {
        if (n > cap_) regrow(n);
    }
    void insert(std::size_t i, const Level& l) {
        if (size_ == cap_) [[unlikely]]
            regrow(cap_ ? 2 * std::size_t{cap_} : 8);
        std::memmove(&data_[i + 1], &data_[i], (size_ - i) * sizeof(Level));
        data_[i] = l;
        ++size_;
    }
    void erase(std::size_t i) {
        std::memmove(&data_[i], &data_[i + 1], (size_ - i - 1) * sizeof(Level));
        --size_;
    }

private:
    [[gnu::noinline]] void regrow(std::size_t n) {
        auto d = std::make_unique_for_overwrite<Level[]>(n);
        if (size_) std::memcpy(d.get(), data_.get(), size_ * sizeof(Level));
        data_ = std::move(d);
        cap_ = static_cast<std::uint32_t>(n);
    }
    std::unique_ptr<Level[]> data_;
    std::uint32_t size_{0}, cap_{0};
};
static_assert(sizeof(LevelVec) == 16);

enum class LadderChange''')
rep('#include <algorithm>\n','#include <algorithm>\n#include <cstring>\n#include <memory>\n')
rep('''        levels_.insert(levels_.begin() + static_cast<std::ptrdiff_t>(i), Level{price, 1, shares});''','''        levels_.insert(i, Level{price, 1, shares});''')
rep('''        if (l.orders == 0) levels_.erase(levels_.begin() + static_cast<std::ptrdiff_t>(i));''','''        if (l.orders == 0) levels_.erase(i);''')
rep('''    std::vector<Level> levels_;
};''','''    LevelVec levels_;
};''')
rep('''struct Book {
    Ladder<true> bids;
    Ladder<false> asks;
    Symbol symbol{};
    std::uint64_t volume{}, notional{}, trades{};  // printable executions (notional in price units x shares)
    std::uint32_t last_price{};
    char trading_state{' '};
    bool listed{false};
''','''// First cache line: everything a message touches. Second: the symbol (stock directory
// and printing only).
struct alignas(64) Book {
    Ladder<true> bids;
    Ladder<false> asks;
    std::uint64_t volume{}, notional{}, trades{};  // printable executions (notional in price units x shares)
    std::uint32_t last_price{};
    char trading_state{' '};
    bool listed{false};
    Symbol symbol{};
''')
rep('''    const Level& best() const { return levels_.back(); }''','''    const Level& best() const { return levels_.back(); }''')
s=s.replace('''struct alignas(64) Book {''','''struct alignas(64) Book {''',1)
s+='\nstatic_assert(offsetof(cpeed::itch::Book, symbol) >= 62 && offsetof(cpeed::itch::Book, listed) < 64);\n'
s=s.replace('#include <array>\n','#include <array>\n#include <cstddef>\n',1)
open(p,'w').write(s)

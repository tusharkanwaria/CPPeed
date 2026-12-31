// How order reference numbers behave on a real ITCH day, and what that means for the
// order table.
//
//   itch_refs FILE            (raw BinaryFILE, mmap'd; decompress the .gz first)
//
// On 30 Jan 2019, references are not one increasing sequence: they come in many
// interleaved increasing runs (steps of 4 to ~50 within a run, runs millions apart), and
// three quarters of adds are below the largest reference seen so far. Within each run,
// most orders are cancelled, executed or replaced soon after they are added. This tool
// measures the age of the order each message touches (newest reference - its reference)
// and simulates a direct-mapped table (slot = ref mod C) with orders that are still live
// when their slot is reused moved to a hash table on the side: how many lookups that side
// table would serve, and how large it gets, for several C.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

std::uint64_t be64(const unsigned char* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}
std::uint32_t be32(const unsigned char* p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
std::uint16_t be16(const unsigned char* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }

struct Window {
    explicit Window(unsigned bits) : bits(bits), slots(std::size_t{1} << bits, 0) {}
    unsigned bits;
    std::vector<std::uint64_t> slots;  // ref+1 of the live order in that slot, 0 = empty
    std::unordered_set<std::uint64_t> spill;
    std::uint64_t spills = 0, side_lookups = 0, lookups = 0, peak_spill = 0;

    std::size_t at(std::uint64_t ref) const { return ref & ((std::uint64_t{1} << bits) - 1); }
    void add(std::uint64_t ref) {
        std::uint64_t& s = slots[at(ref)];
        if (s) {
            spill.insert(s - 1);
            ++spills;
            peak_spill = std::max<std::uint64_t>(peak_spill, spill.size());
        }
        s = ref + 1;
    }
    void touch(std::uint64_t ref) {
        ++lookups;
        if (slots[at(ref)] != ref + 1) ++side_lookups;
    }
    void remove(std::uint64_t ref) {
        std::uint64_t& s = slots[at(ref)];
        if (s == ref + 1) s = 0;
        else spill.erase(ref);
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: itch_refs FILE (raw ITCH 5.0 BinaryFILE)\n");
        return 2;
    }
    const int fd = open(argv[1], O_RDONLY);
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) != 0) {
        std::perror(argv[1]);
        return 1;
    }
    const auto n = static_cast<std::size_t>(st.st_size);
    auto* p = static_cast<const unsigned char*>(mmap(nullptr, n, PROT_READ, MAP_PRIVATE, fd, 0));
    if (p == MAP_FAILED) {
        std::perror("mmap");
        return 1;
    }
    madvise(const_cast<unsigned char*>(p), n, MADV_SEQUENTIAL);

    std::unordered_map<std::uint64_t, std::uint16_t> live;  // ref -> locate
    live.reserve(4u << 20);
    std::vector<Window> windows;
    for (unsigned b : {16u, 18u, 20u, 22u, 24u}) windows.emplace_back(b);

    std::array<std::uint64_t, 65> age_hist{};  // log2 buckets of (newest ref - touched ref)
    std::array<std::uint64_t, 256> types{};
    std::uint64_t adds = 0, add_backwards = 0, max_ref = 0, min_add_ref = ~0ull, touches = 0, unknown = 0;
    std::uint64_t worst_backwards = 0, add_gap_sum = 0, last_add_ref = 0, msgs = 0;
    std::vector<std::uint64_t> per_locate(65536);

    auto note_add = [&](std::uint64_t ref, std::uint16_t loc) {
        ++adds;
        if (adds > 1) {
            if (ref < max_ref) {
                ++add_backwards;
                worst_backwards = std::max(worst_backwards, max_ref - ref);
            } else {
                add_gap_sum += ref - last_add_ref;
            }
        }
        last_add_ref = ref;
        max_ref = std::max(max_ref, ref);
        min_add_ref = std::min(min_add_ref, ref);
        live[ref] = loc;
        for (auto& w : windows) w.add(ref);
    };
    auto note_touch = [&](std::uint64_t ref, bool gone) {
        ++touches;
        if (!live.count(ref)) {
            ++unknown;
            return;
        }
        const std::uint64_t age = max_ref - ref;
        ++age_hist[age ? 64 - __builtin_clzll(age) : 0];
        for (auto& w : windows) w.touch(ref);
        if (gone) {
            live.erase(ref);
            for (auto& w : windows) w.remove(ref);
        }
    };
    // Executions and cancels may leave shares open; track them so `gone` is right.
    std::unordered_map<std::uint64_t, std::uint32_t> open;
    open.reserve(4u << 20);

    std::size_t off = 0;
    while (off + 2 <= n) {
        const std::size_t len = be16(p + off);
        const unsigned char* m = p + off + 2;
        off += 2 + len;
        if (off > n || len == 0) break;
        ++msgs;
        ++types[m[0]];
        if (len >= 3) ++per_locate[be16(m + 1)];
        switch (m[0]) {
            case 'A':
            case 'F': {
                const std::uint64_t ref = be64(m + 11);
                open[ref] = be32(m + 20);
                note_add(ref, be16(m + 1));
                break;
            }
            case 'E':
            case 'C':
            case 'X': {
                const std::uint64_t ref = be64(m + 11);
                const std::uint32_t sh = be32(m + 19);
                auto it = open.find(ref);
                bool gone = false;
                if (it != open.end()) {
                    it->second -= std::min(it->second, sh);
                    gone = it->second == 0;
                    if (gone) open.erase(it);
                }
                note_touch(ref, gone);
                break;
            }
            case 'D': {
                const std::uint64_t ref = be64(m + 11);
                open.erase(ref);
                note_touch(ref, true);
                break;
            }
            case 'U': {
                const std::uint64_t old_ref = be64(m + 11), new_ref = be64(m + 19);
                const auto it = live.find(old_ref);
                const std::uint16_t loc = it == live.end() ? 0 : it->second;
                open.erase(old_ref);
                note_touch(old_ref, true);
                open[new_ref] = be32(m + 27);
                note_add(new_ref, loc);
                break;
            }
            default:
                break;
        }
    }

    std::printf("messages %llu, adds (A/F/U new) %llu, order touches (E/C/X/D/U old) %llu, unknown %llu\n",
                (unsigned long long)msgs, (unsigned long long)adds, (unsigned long long)touches,
                (unsigned long long)unknown);
    std::printf("reference range %llu .. %llu (%.2f refs per add); adds below the running max: %llu (worst %llu back)\n",
                (unsigned long long)min_add_ref, (unsigned long long)max_ref,
                adds > 1 ? double(max_ref - min_add_ref) / double(adds - 1) : 0.0, (unsigned long long)add_backwards,
                (unsigned long long)worst_backwards);
    std::printf("mean gap between consecutive increasing adds: %.2f refs\n",
                adds > 1 ? double(add_gap_sum) / double(adds - 1 - add_backwards) : 0.0);

    std::printf("\nAge of the touched order (newest ref - its ref):\n| age below | share | cumulative |\n|---|---|---|\n");
    double cum = 0;
    const double total = double(touches - unknown);
    for (int b = 0; b < 65; ++b) {
        if (!age_hist[b]) continue;
        cum += double(age_hist[b]);
        std::printf("| 2^%d | %.2f%% | %.2f%% |\n", b, 100.0 * double(age_hist[b]) / total, 100.0 * cum / total);
    }

    std::printf("\nDirect-mapped table, slot = ref mod C, long-lived orders spilled to a side table:\n");
    std::printf("| C (slots) | memory at 16 B/slot | lookups served by the side table | orders spilled | peak side-table size |\n|---|---|---|---|---|\n");
    for (const auto& w : windows)
        std::printf("| 2^%u | %llu MB | %.3f%% | %llu | %llu |\n", w.bits,
                    (unsigned long long)((std::uint64_t{16} << w.bits) >> 20),
                    100.0 * double(w.side_lookups) / double(w.lookups), (unsigned long long)w.spills,
                    (unsigned long long)w.peak_spill);

    std::sort(per_locate.begin(), per_locate.end(), std::greater<>());
    std::uint64_t top = 0, all = 0;
    for (std::size_t i = 0; i < per_locate.size(); ++i) {
        all += per_locate[i];
        if (i < 100) top += per_locate[i];
    }
    std::printf("\nmessages for the busiest 100 of %zu symbols: %.1f%%\n",
                std::size_t(std::count_if(per_locate.begin(), per_locate.end(), [](auto v) { return v > 0; })),
                100.0 * double(top) / double(all));
    return 0;
}

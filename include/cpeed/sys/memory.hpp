#pragma once
// Memory for hot-path data structures: allocated once, backed by huge pages where the
// machine allows it, faulted in up front and optionally locked, so the hot path never
// takes a page fault or a TLB walk it could have avoided.
//
//   explicit huge pages  MAP_HUGETLB, needs `vm.nr_hugepages` reserved (root)
//   transparent (THP)    madvise(MADV_HUGEPAGE): the kernel backs the range with 2 MB
//                        pages when it can (THP setting "madvise" or "always")
//   small                4 KB pages (MADV_NOHUGEPAGE), for comparison
#include <sys/mman.h>
#include <unistd.h>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <utility>

namespace cpeed::sys {

enum class PageMode : std::uint8_t { Auto, Explicit, Transparent, Small };
enum class PageKind : std::uint8_t { None, Explicit2M, Transparent, Small };

inline constexpr std::size_t kSmallPage = 4096;
inline constexpr std::size_t kHugePage = 2u << 20;

inline const char* to_string(PageKind k) {
    switch (k) {
        case PageKind::Explicit2M: return "2 MB huge pages (hugetlbfs)";
        case PageKind::Transparent: return "transparent huge pages (madvise)";
        case PageKind::Small: return "4 KB pages";
        default: return "none";
    }
}

class PageBuffer {
public:
    PageBuffer() = default;
    ~PageBuffer() { release(); }
    PageBuffer(PageBuffer&& o) noexcept { *this = std::move(o); }
    PageBuffer& operator=(PageBuffer&& o) noexcept {
        if (this != &o) {
            release();
            p_ = std::exchange(o.p_, nullptr);
            n_ = std::exchange(o.n_, 0);
            kind_ = std::exchange(o.kind_, PageKind::None);
        }
        return *this;
    }
    PageBuffer(const PageBuffer&) = delete;
    PageBuffer& operator=(const PageBuffer&) = delete;

    // Zero-filled memory of at least `bytes`. Returns an empty buffer if mmap fails.
    static PageBuffer allocate(std::size_t bytes, PageMode mode = PageMode::Auto, bool prefault = true) {
        PageBuffer b;
        if (bytes == 0) return b;
        if (mode == PageMode::Auto || mode == PageMode::Explicit) {
            const std::size_t n = round_up(bytes, kHugePage);
            void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
            if (p != MAP_FAILED) {
                b.p_ = p;
                b.n_ = n;
                b.kind_ = PageKind::Explicit2M;
            } else if (mode == PageMode::Explicit) {
                return b;
            }
        }
        if (!b.p_) {
            const bool huge = mode != PageMode::Small;
            const std::size_t n = round_up(bytes, huge ? kHugePage : kSmallPage);
            // Over-allocate by one huge page so the range can be 2 MB aligned: THP only
            // backs aligned 2 MB extents.
            const std::size_t map = huge ? n + kHugePage : n;
            void* p = mmap(nullptr, map, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) return b;
            char* base = static_cast<char*>(p);
            char* start = base;
            if (huge) {
                const std::size_t mis = reinterpret_cast<std::uintptr_t>(base) % kHugePage;
                start = base + (mis ? kHugePage - mis : 0);
                if (start > base) munmap(base, static_cast<std::size_t>(start - base));
                char* end = base + map;
                if (end > start + n) munmap(start + n, static_cast<std::size_t>(end - (start + n)));
            }
            b.p_ = start;
            b.n_ = n;
            b.kind_ = huge ? PageKind::Transparent : PageKind::Small;
            madvise(b.p_, n, huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
        }
        if (prefault) b.prefault();
        return b;
    }

    // Touch every page now so first use on the hot path does not fault.
    void prefault() {
        auto* p = static_cast<volatile unsigned char*>(p_);
        for (std::size_t off = 0; off < n_; off += kSmallPage) p[off] = 0;
    }

    void* data() const { return p_; }
    std::size_t size() const { return n_; }
    PageKind kind() const { return kind_; }
    explicit operator bool() const { return p_ != nullptr; }

    // Bytes of this mapping the kernel actually backs with huge pages (from smaps).
    std::size_t huge_bytes() const {
        if (kind_ == PageKind::Explicit2M) return n_;
        std::ifstream f("/proc/self/smaps");
        std::string line;
        bool in = false;
        const auto start = reinterpret_cast<std::uintptr_t>(p_);
        while (std::getline(f, line)) {
            if (!line.empty() && std::isxdigit(static_cast<unsigned char>(line[0])) && line.find('-') != std::string::npos) {
                const auto lo = std::stoull(line.substr(0, line.find('-')), nullptr, 16);
                const auto hi = std::stoull(line.substr(line.find('-') + 1), nullptr, 16);
                in = lo <= start && start < hi;
            } else if (in && line.rfind("AnonHugePages:", 0) == 0) {
                return std::stoull(line.substr(14)) * 1024;
            }
        }
        return 0;
    }

private:
    static std::size_t round_up(std::size_t n, std::size_t a) { return (n + a - 1) / a * a; }
    void release() {
        if (p_) munmap(p_, n_);
        p_ = nullptr;
        n_ = 0;
        kind_ = PageKind::None;
    }
    void* p_{nullptr};
    std::size_t n_{0};
    PageKind kind_{PageKind::None};
};

// Lock current and future pages in RAM (no swap-out, no lazy faults after touch).
// Needs CAP_IPC_LOCK or a large enough RLIMIT_MEMLOCK.
inline bool lock_memory() { return mlockall(MCL_CURRENT | MCL_FUTURE) == 0; }

inline std::size_t hugepages_free() {
    std::ifstream f("/proc/meminfo");
    std::string k;
    std::size_t v;
    while (f >> k >> v)
        if (k == "HugePages_Free:") return v;
    return 0;
}

// Reserve `n` explicit 2 MB pages (root only). Returns the number actually available.
inline std::size_t reserve_hugepages(std::size_t n) {
    {
        std::ofstream f("/proc/sys/vm/nr_hugepages");
        if (f) f << n;
    }
    return hugepages_free();
}

}  // namespace cpeed::sys

#pragma once
// Hardware performance counters for the calling thread, via perf_event_open(2).
// Counts user-space events only. Unavailable counters (VMs often hide the PMU, or
// kernel.perf_event_paranoid forbids them) read as "n/a" instead of failing.
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace cpeed::sys {

class PerfCounters {
public:
    enum Event : int { Cycles, Instructions, CacheMisses, BranchMisses, DtlbLoadMisses, L1dLoadMisses, kEvents };

    static constexpr std::array<const char*, kEvents> kNames{"cycles", "instructions", "LLC misses", "branch misses",
                                                             "dTLB load misses", "L1d load misses"};

    struct Sample {
        std::array<double, kEvents> value{};
        std::array<bool, kEvents> valid{};
        double get(Event e) const { return valid[e] ? value[e] : -1; }
        double ipc() const {
            return valid[Cycles] && valid[Instructions] && value[Cycles] > 0 ? value[Instructions] / value[Cycles] : -1;
        }
    };

    PerfCounters() {
        open(Cycles, PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES);
        open(Instructions, PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS);
        open(CacheMisses, PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES);
        open(BranchMisses, PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES);
        open(DtlbLoadMisses, PERF_TYPE_HW_CACHE,
             PERF_COUNT_HW_CACHE_DTLB | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16));
        open(L1dLoadMisses, PERF_TYPE_HW_CACHE,
             PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16));
    }
    ~PerfCounters() {
        for (int fd : fd_)
            if (fd >= 0) ::close(fd);
    }
    PerfCounters(const PerfCounters&) = delete;
    PerfCounters& operator=(const PerfCounters&) = delete;

    bool any() const {
        for (int fd : fd_)
            if (fd >= 0) return true;
        return false;
    }

    void start() {
        for (int fd : fd_)
            if (fd >= 0) {
                ioctl(fd, PERF_EVENT_IOC_RESET, 0);
                ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
            }
    }

    // Counts since start(), scaled up if the kernel multiplexed the counters.
    Sample stop() {
        Sample s;
        for (int e = 0; e < kEvents; ++e) {
            if (fd_[e] < 0) continue;
            ioctl(fd_[e], PERF_EVENT_IOC_DISABLE, 0);
            std::uint64_t r[3]{};  // value, time enabled, time running
            if (::read(fd_[e], r, sizeof r) != static_cast<ssize_t>(sizeof r) || r[2] == 0) continue;
            s.value[e] = static_cast<double>(r[0]) * static_cast<double>(r[1]) / static_cast<double>(r[2]);
            s.valid[e] = true;
        }
        return s;
    }

    // "1.92 IPC, 0.8 LLC misses, ..." per `per` units of work (e.g. per message).
    static std::string describe(const Sample& s, double per) {
        std::string out;
        char buf[96];
        if (s.ipc() >= 0) {
            std::snprintf(buf, sizeof buf, "IPC %.2f", s.ipc());
            out += buf;
        }
        for (int e = Cycles; e < kEvents; ++e) {
            if (!s.valid[e] || e == Instructions) continue;
            std::snprintf(buf, sizeof buf, "%s%.2f %s", out.empty() ? "" : ", ", s.value[e] / per, kNames[e]);
            out += buf;
        }
        return out.empty() ? "counters n/a" : out;
    }

private:
    void open(Event e, std::uint32_t type, std::uint64_t config) {
        perf_event_attr a{};
        a.size = sizeof a;
        a.type = type;
        a.config = config;
        a.disabled = 1;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        fd_[e] = static_cast<int>(syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    }
    std::array<int, kEvents> fd_{-1, -1, -1, -1, -1, -1};
};

}  // namespace cpeed::sys

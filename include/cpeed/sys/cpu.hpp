#pragma once
// Thread placement and a report of the machine settings that decide latency
// (so every benchmark result says what it was measured on).
#include <pthread.h>
#include <sched.h>
#include <sys/utsname.h>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

namespace cpeed::sys {

inline bool pin_thread(int core) {
    if (core < 0) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<unsigned>(core), &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
}

// SCHED_FIFO keeps the kernel from preempting the thread for ordinary tasks. Needs
// CAP_SYS_NICE; on a non-isolated core it can starve the system, so it is opt-in.
inline bool set_fifo_priority(int prio) {
    sched_param p{};
    p.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &p) == 0;
}

inline int current_core() { return sched_getcpu(); }

inline std::string read_line(const char* path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

inline std::string cpu_model() {
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("model name", 0) == 0) return line.substr(line.find(':') + 2);
    return "unknown";
}

struct MachineReport {
    std::string cpu, kernel, isolated, nohz_full, governor, thp;
    unsigned threads{};
    std::string summary() const {
        char buf[512];
        std::snprintf(buf, sizeof buf, "%s, %u hw threads, kernel %s, isolated cores [%s], nohz_full [%s], governor %s, THP %s",
                      cpu.c_str(), threads, kernel.c_str(), isolated.empty() ? "none" : isolated.c_str(),
                      nohz_full.empty() ? "none" : nohz_full.c_str(), governor.empty() ? "n/a" : governor.c_str(),
                      thp.c_str());
        return buf;
    }
};

inline MachineReport machine_report() {
    MachineReport r;
    r.cpu = cpu_model();
    utsname u{};
    if (uname(&u) == 0) r.kernel = u.release;
    r.isolated = read_line("/sys/devices/system/cpu/isolated");
    r.nohz_full = read_line("/sys/devices/system/cpu/nohz_full");
    r.governor = read_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
    r.thp = read_line("/sys/kernel/mm/transparent_hugepage/enabled");
    r.threads = std::thread::hardware_concurrency();
    return r;
}

}  // namespace cpeed::sys

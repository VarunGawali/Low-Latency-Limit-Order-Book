#pragma once

// Hardware performance counters around one code region (Linux perf_event_open).
//
// Why not just `perf stat ./lob_bench`? That counts the whole process,
// including generating 1.2M random messages and the warm-up phase. Here the
// counters are enabled only around the measured loop, so misses per operation
// describe the order book alone.
//
// Each counter is opened separately: if the CPU/VM doesn't expose one (common
// under virtualization, e.g. WSL2), it is reported as unavailable and the rest
// still work. If more counters are requested than the PMU has slots, the kernel
// time-multiplexes them; values are scaled by enabled/running time.
//
// On non-Linux platforms everything reports unavailable.

#include <cstdint>
#include <vector>

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstring>
#endif

namespace bench {

class PerfCounters {
public:
    struct Reading {
        const char*   name;
        double        value;      // scaled count (0 if unavailable)
        bool          available;
        bool          multiplexed;
    };

    PerfCounters() {
#if defined(__linux__)
        constexpr auto cache = [](std::uint64_t id, std::uint64_t op, std::uint64_t result) {
            return id | (op << 8) | (result << 16);
        };
        add("cycles", PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES);
        add("instructions", PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS);
        add("L1d-loads", PERF_TYPE_HW_CACHE,
            cache(PERF_COUNT_HW_CACHE_L1D, PERF_COUNT_HW_CACHE_OP_READ, PERF_COUNT_HW_CACHE_RESULT_ACCESS));
        add("L1d-load-misses", PERF_TYPE_HW_CACHE,
            cache(PERF_COUNT_HW_CACHE_L1D, PERF_COUNT_HW_CACHE_OP_READ, PERF_COUNT_HW_CACHE_RESULT_MISS));
        add("LLC-references", PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_REFERENCES);
        add("LLC-misses", PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES);
        add("dTLB-load-misses", PERF_TYPE_HW_CACHE,
            cache(PERF_COUNT_HW_CACHE_DTLB, PERF_COUNT_HW_CACHE_OP_READ, PERF_COUNT_HW_CACHE_RESULT_MISS));
        add("branch-misses", PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES);
#else
        for (const char* n : {"cycles", "instructions", "L1d-loads", "L1d-load-misses", "LLC-references",
                              "LLC-misses", "dTLB-load-misses", "branch-misses"}) {
            counters_.push_back({n, -1});
        }
#endif
    }

    ~PerfCounters() {
#if defined(__linux__)
        for (const auto& c : counters_) {
            if (c.fd >= 0) close(c.fd);
        }
#endif
    }

    PerfCounters(const PerfCounters&) = delete;
    PerfCounters& operator=(const PerfCounters&) = delete;

    void start() {
#if defined(__linux__)
        for (const auto& c : counters_) {
            if (c.fd < 0) continue;
            ioctl(c.fd, PERF_EVENT_IOC_RESET, 0);
            ioctl(c.fd, PERF_EVENT_IOC_ENABLE, 0);
        }
#endif
    }

    void stop() {
#if defined(__linux__)
        for (const auto& c : counters_) {
            if (c.fd >= 0) ioctl(c.fd, PERF_EVENT_IOC_DISABLE, 0);
        }
#endif
    }

    std::vector<Reading> read() const {
        std::vector<Reading> out;
        for (const auto& c : counters_) {
            Reading r{c.name, 0.0, false, false};
#if defined(__linux__)
            std::uint64_t v[3] = {0, 0, 0};  // value, time_enabled, time_running
            if (c.fd >= 0 && ::read(c.fd, v, sizeof v) == static_cast<ssize_t>(sizeof v) && v[2] > 0) {
                r.available = true;
                r.multiplexed = v[2] < v[1];
                r.value = static_cast<double>(v[0]) * static_cast<double>(v[1]) / static_cast<double>(v[2]);
            }
#endif
            out.push_back(r);
        }
        return out;
    }

    bool any_available() const {
        for (const auto& r : read()) {
            if (r.available) return true;
        }
        return false;
    }

private:
    struct Counter {
        const char* name;
        int fd;
    };

#if defined(__linux__)
    void add(const char* name, std::uint32_t type, std::uint64_t config) {
        perf_event_attr attr;
        std::memset(&attr, 0, sizeof attr);
        attr.size = sizeof attr;
        attr.type = type;
        attr.config = config;
        attr.disabled = 1;
        attr.exclude_kernel = 1;  // user-space only: works without root at perf_event_paranoid <= 2
        attr.exclude_hv = 1;
        attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        const long fd = syscall(SYS_perf_event_open, &attr, 0 /*this process*/, -1 /*any cpu*/, -1, 0);
        counters_.push_back({name, static_cast<int>(fd)});
    }
#endif

    std::vector<Counter> counters_;
};

}  // namespace bench

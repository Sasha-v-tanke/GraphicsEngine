#pragma once

#include <benchmark/benchmark.h>

#if defined(__linux__) || defined(__APPLE__)
    #include <sys/resource.h>
#endif

namespace NEcsWorkload {

// Process lifetime high-water RSS includes setup, runtime, other cases and worker stacks.
// It is not a per-operation allocation peak. Run one case per process for comparisons.
inline void ReportMemory(benchmark::State& state) {
    state.counters["allocations_available"] = 0;
    state.counters["process_peak_rss_available"] = 0;
#if defined(__linux__) || defined(__APPLE__)
    struct rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        double bytes = static_cast<double>(usage.ru_maxrss);
    #if defined(__linux__)
        bytes *= 1024;
    #endif
        state.counters["process_peak_rss_bytes"] = bytes;
        state.counters["process_peak_rss_available"] = 1;
    }
#endif
}

} // namespace NEcsWorkload

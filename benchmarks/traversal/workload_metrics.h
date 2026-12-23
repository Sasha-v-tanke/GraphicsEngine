#pragma once

#include <cstdint>

#include <benchmark/benchmark.h>

#if defined(__linux__) || defined(__APPLE__)
    #include <sys/resource.h>
#endif

namespace NEcsWorkload {

// Optional benchmark-executable-only instrumentation, never linked into the runtime library.
void BeginAllocations();
std::uint64_t EndAllocations();

inline void ReportAllocations(benchmark::State& state, std::uint64_t count) {
#ifdef GE_WORKLOAD_COUNT_NEW
    state.counters["allocations_available"] = 1;
    state.counters["cpp_new_calls_per_iteration"] = static_cast<double>(count) / state.iterations();
#else
    static_cast<void>(count);
    state.counters["allocations_available"] = 0;
#endif
}

// Process lifetime high-water RSS includes setup, runtime, other cases and worker stacks.
// It is not a per-operation allocation peak. Run one case per process for comparisons.
inline void ReportMemory(benchmark::State& state) {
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

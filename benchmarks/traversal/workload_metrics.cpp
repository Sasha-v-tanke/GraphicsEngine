#include "workload_metrics.h"

#ifdef GE_WORKLOAD_COUNT_NEW
    #include <atomic>
    #include <cstdlib>
    #include <new>
    #include <thread>

namespace {
std::atomic<bool> active{false};
std::atomic<std::uint64_t> calls{0};

void Count() noexcept {
    if (active.load(std::memory_order_relaxed)) {
        calls.fetch_add(1, std::memory_order_relaxed);
    }
}

void* Allocate(std::size_t size, std::size_t alignment) {
    for (;;) {
        void* value = nullptr;
        if (alignment == 0) {
            value = std::malloc(size == 0 ? 1 : size);
        } else if (posix_memalign(&value, alignment, size == 0 ? 1 : size) != 0) {
            value = nullptr;
        }
        if (value != nullptr) {
            Count();
            return value;
        }
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) {
            throw std::bad_alloc{};
        }
        handler();
    }
}
} // namespace

void* operator new(std::size_t size) {
    return Allocate(size, 0);
}
void* operator new[](std::size_t size) {
    return Allocate(size, 0);
}
void* operator new(std::size_t size, std::align_val_t alignment) {
    return Allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return Allocate(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* value) noexcept {
    std::free(value);
}
void operator delete[](void* value) noexcept {
    std::free(value);
}
void operator delete(void* value, std::size_t) noexcept {
    std::free(value);
}
void operator delete[](void* value, std::size_t) noexcept {
    std::free(value);
}
void operator delete(void* value, std::align_val_t) noexcept {
    std::free(value);
}
void operator delete[](void* value, std::align_val_t) noexcept {
    std::free(value);
}
void operator delete(void* value, std::size_t, std::align_val_t) noexcept {
    std::free(value);
}
void operator delete[](void* value, std::size_t, std::align_val_t) noexcept {
    std::free(value);
}
#endif

namespace NEcsWorkload {
void BeginAllocations() {
#ifdef GE_WORKLOAD_COUNT_NEW
    calls.store(0, std::memory_order_relaxed);
    active.store(true, std::memory_order_release);
#endif
}

std::uint64_t EndAllocations() {
#ifdef GE_WORKLOAD_COUNT_NEW
    active.store(false, std::memory_order_release);
    return calls.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}
#ifdef GE_WORKLOAD_COUNT_NEW
namespace {
void ProbeAllocations() {
    void* scalar = ::operator new(32);
    void* array = ::operator new[](32);
    void* aligned = ::operator new(64, std::align_val_t{64});
    void* nothrow = ::operator new(32, std::nothrow);
    benchmark::DoNotOptimize(scalar);
    benchmark::DoNotOptimize(array);
    benchmark::DoNotOptimize(aligned);
    benchmark::DoNotOptimize(nothrow);
    ::operator delete(scalar);
    ::operator delete[](array);
    ::operator delete(aligned, std::align_val_t{64});
    ::operator delete(nothrow);
}

void BM_EcsAllocationProbe(benchmark::State& state) {
    for ([[maybe_unused]] auto _: state) {
        ProbeAllocations();
        BeginAllocations();
        ProbeAllocations();
        const std::uint64_t local = EndAllocations();
        std::atomic<bool> ready{false};
        std::atomic<bool> go{false};
        std::atomic<bool> done{false};
        std::thread worker{[&] {
            ready.store(true, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            ProbeAllocations();
            done.store(true, std::memory_order_release);
        }};
        while (!ready.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        BeginAllocations();
        go.store(true, std::memory_order_release);
        while (!done.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        const std::uint64_t remote = EndAllocations();
        worker.join();
        ProbeAllocations();
        const std::uint64_t inactive = EndAllocations();
        if (local != 4 || remote != 4 || inactive != remote) {
            state.SkipWithError("Allocation probe failed");
            break;
        }
    }
}
BENCHMARK(BM_EcsAllocationProbe);
} // namespace
#endif
} // namespace NEcsWorkload

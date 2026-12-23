#include "workload_metrics.h"

#ifdef GE_WORKLOAD_COUNT_NEW
    #include <atomic>
    #include <cstdlib>
    #include <new>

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
} // namespace NEcsWorkload

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace NGraphics {

struct MemoryByteCounter {
    std::optional<std::uint64_t> CurrentBytes = {};
    std::optional<std::uint64_t> HighWaterBytes = {};
};

struct MemoryHeapBudget {
    bool DeviceLocal = false;
    std::optional<std::uint64_t> BudgetBytes = {};
    MemoryByteCounter Used = {};
    MemoryByteCounter Reserved = {};
};

struct MemoryBudgetSnapshot {
    std::uint64_t OwnerId = 0;
    std::uint64_t QueueEpoch = 0;
    // Index is stable for this owner and epoch. Empty means heap telemetry is unavailable.
    std::vector<MemoryHeapBudget> Heaps;
    MemoryByteCounter StagingPending = {};
    MemoryByteCounter RetiredAwaitingCompletion = {};
    MemoryByteCounter Transient = {};
    MemoryByteCounter Persistent = {};
};

} // namespace NGraphics

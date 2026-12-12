#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <span>

namespace NGraphics {

namespace NBackend {
class ReadbackState;
}

struct BufferReadbackRange {
    std::uint64_t OffsetBytes = 0;
    std::uint64_t SizeBytes = 0;
};

// One complete mip and array layer. Results are tightly packed in the source format.
struct ImageReadbackSubresource {
    std::uint32_t MipLevel = 0;
    std::uint32_t ArrayLayer = 0;
};

enum class EReadbackStatus {
    INVALID,
    PENDING,
    READY,
    CANCELLED,
    DEVICE_LOST,
    FAILED,
};

// Each copy retains the operation and its immutable CPU bytes. Independent copies
// can be used on any thread. Synchronize reassignment or Release of the same copy.
class ReadbackOperation final {
public:
    ReadbackOperation() = default;

    // Observation and cancellation perform no GPU calls. The graphics owner polls
    // submitted work and publishes a terminal result.
    [[nodiscard]] EReadbackStatus GetStatus() const noexcept;
    [[nodiscard]] std::exception_ptr GetFailure() const noexcept;
    // Empty until READY. The view is valid while a copy of this operation is retained.
    [[nodiscard]] std::span<const std::byte> GetBytes() const noexcept;
    // Wins only while PENDING. Native work still retires at its exact completion.
    [[nodiscard]] bool Cancel() const noexcept;
    void Release() noexcept;

private:
    friend class NBackend::ReadbackState;

    explicit ReadbackOperation(std::shared_ptr<NBackend::ReadbackState> state) noexcept;

private:
    std::shared_ptr<NBackend::ReadbackState> m_state;
};

} // namespace NGraphics

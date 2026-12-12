#pragma once

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <vector>

#include <graphics/readback.h>

namespace NGraphics::NBackend {

// One producer on the graphics owner lane. Readers and cancellation share no native state.
class ReadbackState final: public std::enable_shared_from_this<ReadbackState> {
public:
    [[nodiscard]] ReadbackOperation MakeOperation();
    [[nodiscard]] EReadbackStatus GetStatus() const noexcept;
    void Publish(std::vector<std::byte> bytes) noexcept;
    void Fail(EReadbackStatus status, std::exception_ptr failure = {}) noexcept;

private:
    friend class NGraphics::ReadbackOperation;

    [[nodiscard]] bool Finish(EReadbackStatus status) noexcept;

private:
    std::atomic<EReadbackStatus> m_status = EReadbackStatus::PENDING;
    std::vector<std::byte> m_bytes;
    std::exception_ptr m_failure;
};

} // namespace NGraphics::NBackend

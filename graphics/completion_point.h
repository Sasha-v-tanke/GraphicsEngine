#pragma once

#include <cstdint>

namespace NGraphics {
namespace NBackend {
class CompletionAccess;
}

class CompletionPoint {
public:
    CompletionPoint() = default;

    [[nodiscard]] bool IsValid() const noexcept {
        return m_ownerId != 0 && m_value != 0 && m_queueId != 0 && m_queueEpoch != 0;
    }

    [[nodiscard]] std::uint64_t GetValue() const noexcept {
        return m_value;
    }

    [[nodiscard]] friend bool operator==(CompletionPoint left, CompletionPoint right) noexcept = default;

private:
    CompletionPoint(std::uint64_t ownerId,
                    std::uint64_t value,
                    std::uint32_t queueId = 1,
                    std::uint64_t queueEpoch = 1) noexcept
        : m_ownerId(ownerId)
        , m_value(value)
        , m_queueId(queueId)
        , m_queueEpoch(queueEpoch) {
    }

    std::uint64_t m_ownerId = 0;
    std::uint64_t m_value = 0;

    std::uint32_t m_queueId = 0;
    std::uint64_t m_queueEpoch = 0;

    friend class Graphics;
    friend class NBackend::CompletionAccess;
};

} // namespace NGraphics

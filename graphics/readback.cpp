#include "readback.h"

#include <atomic>
#include <utility>

#include <graphics/backend/readback_state.h>

namespace NGraphics {

ReadbackOperation::ReadbackOperation(std::shared_ptr<NBackend::ReadbackState> state) noexcept
    : m_state(std::move(state)) {
}

EReadbackStatus ReadbackOperation::GetStatus() const noexcept {
    return m_state ? m_state->GetStatus() : EReadbackStatus::INVALID;
}

std::exception_ptr ReadbackOperation::GetFailure() const noexcept {
    return GetStatus() == EReadbackStatus::FAILED ? m_state->m_failure : std::exception_ptr{};
}

std::span<const std::byte> ReadbackOperation::GetBytes() const noexcept {
    return GetStatus() == EReadbackStatus::READY ? std::span<const std::byte>{m_state->m_bytes}
                                                 : std::span<const std::byte>{};
}

bool ReadbackOperation::Cancel() const noexcept {
    return m_state && m_state->Finish(EReadbackStatus::CANCELLED);
}

void ReadbackOperation::Release() noexcept {
    m_state.reset();
}

ReadbackOperation NBackend::ReadbackState::MakeOperation() {
    return ReadbackOperation{shared_from_this()};
}

EReadbackStatus NBackend::ReadbackState::GetStatus() const noexcept {
    return m_status.load(std::memory_order_acquire);
}

void NBackend::ReadbackState::Publish(std::vector<std::byte> bytes) noexcept {
    m_bytes.swap(bytes);
    if (!Finish(EReadbackStatus::READY)) {
        m_bytes.swap(bytes);
    }
}

void NBackend::ReadbackState::Fail(EReadbackStatus status, std::exception_ptr failure) noexcept {
    m_failure = std::move(failure);
    if (!Finish(status)) {
        m_failure = {};
    }
}

bool NBackend::ReadbackState::Finish(EReadbackStatus status) noexcept {
    EReadbackStatus pending = EReadbackStatus::PENDING;
    return m_status.compare_exchange_strong(pending, status, std::memory_order_release, std::memory_order_relaxed);
}

} // namespace NGraphics

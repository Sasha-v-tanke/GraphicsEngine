#pragma once

#include <cstdint>
#include <span>

#include <GraphicsEngine/graphics/graphics.h>
#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>

namespace NGraphics::NBackend {

// Backend integration shares the global owner namespace with Graphics.
class CompletionAccess final {
public:
    [[nodiscard]] static std::uint64_t NewOwner() {
        return Graphics::AcquireOwnerId();
    }

    [[nodiscard]] static CompletionPoint
    Make(std::uint64_t owner, std::uint64_t value, std::uint32_t queue = 1, std::uint64_t epoch = 1) noexcept {
        return {owner, value, queue, epoch};
    }

    [[nodiscard]] static bool Owns(CompletionPoint point, std::uint64_t owner) noexcept {
        return point.IsValid() && point.m_ownerId == owner;
    }

    [[nodiscard]] static std::uint32_t GetQueue(CompletionPoint point) noexcept {
        return point.m_queueId;
    }

    [[nodiscard]] static std::uint64_t GetQueueEpoch(CompletionPoint point) noexcept {
        return point.m_queueEpoch;
    }

    [[nodiscard]] static bool IsCovered(CompletionPoint point, CompletionPoint observed) noexcept {
        return Owns(point, observed.m_ownerId) && point.m_queueId == observed.m_queueId &&
               point.m_queueEpoch == observed.m_queueEpoch && point.m_value <= observed.m_value;
    }

    static void ValidateOwner(const CompletionSet& set, std::uint64_t owner) {
        const std::span<const CompletionPoint> points = set.GetPoints();
        if (points.empty()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "No accepted GPU work");
        }
        for (const CompletionPoint point: points) {
            if (!Owns(point, owner)) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Foreign or stale GPU completion owner");
            }
        }
    }

    static void ValidateDefaultQueue(CompletionPoint point) {
        if (GetQueue(point) != 1 || GetQueueEpoch(point) != 1) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Foreign or stale GPU completion queue");
        }
    }

    [[nodiscard]] static ESubmissionDrainStatus Drain(Graphics& graphics, const CompletionSet& completion);

    template<typename Query>
    [[nodiscard]] static ECompletionStatus GetStatus(const CompletionSet& set, std::uint64_t owner, Query query) {
        ValidateOwner(set, owner);
        bool isPending = false;
        bool hasFailure = false;
        for (const CompletionPoint point: set.GetPoints()) {
            const ECompletionStatus status = query(point);
            isPending |= status == ECompletionStatus::PENDING;
            hasFailure |= status == ECompletionStatus::FAILED;
        }
        if (isPending) {
            return ECompletionStatus::PENDING;
        }
        return hasFailure ? ECompletionStatus::FAILED : ECompletionStatus::SUCCEEDED;
    }
};

} // namespace NGraphics::NBackend

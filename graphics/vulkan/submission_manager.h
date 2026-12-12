#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>
#include <vulkan.h>

#include <GraphicsEngine/graphics/completion_set.h>
#include <GraphicsEngine/graphics/vulkan/device.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NGraphics::NBackend {
class SubmissionRetirementQueue;
}

namespace NVulkan {

struct VulkanQueueCompletion {
    std::uint64_t Value = 0;
};

enum class EVulkanSubmissionShutdown {
    DRAINED,
    DEVICE_LOST,
};

struct VulkanQueueSubmitInfo {
    std::vector<VkSemaphoreSubmitInfo> WaitSemaphores;
    std::vector<VkCommandBufferSubmitInfo> CommandBuffers;
    std::vector<VkSemaphoreSubmitInfo> SignalSemaphores;
    VkFence Fence = VK_NULL_HANDLE;
    // Strong immutable representation owners for every native resource referenced by this work.
    // Device, VMA allocator and resource-state tracker must outlive retained allocations.
    std::vector<std::shared_ptr<const void>> ResourceUses = {};
};

class VulkanSubmissionManager final: public NCommon::NonTransferable {
public:
    explicit VulkanSubmissionManager(const VulkanDevice& device);

    ~VulkanSubmissionManager();

    [[nodiscard]] VulkanQueueCompletion SubmitGraphics(const VulkanQueueSubmitInfo& submitInfo);
    [[nodiscard]] const VulkanDevice& GetDevice() const noexcept {
        return m_device;
    }

    // Identifies this submission manager's graphics timeline, even if native handles recycle.
    [[nodiscard]] std::uint64_t GetQueueEpoch() const noexcept;

    [[nodiscard]] bool IsCompleted(VulkanQueueCompletion completion) const;

    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(VulkanQueueCompletion completion) const;

    [[nodiscard]] bool IsDeviceLost() const noexcept;

    // Observes accepted retention without polling the GPU or waiting for the queue lock.
    [[nodiscard]] std::vector<std::weak_ptr<const void>> CopyPendingResourceOwners() const;

    // Host observation only; completion polling/waiting never runs representation deleters.
    void Wait(VulkanQueueCompletion completion, std::uint64_t timeoutNanoseconds) const;
    // Nonblocking collection on the resource-owner lane, serialized with recording/tracker writes.
    void ReleaseCompleted() const;
    // Host-only shutdown, after all publishers/recorders stop. Closes admission.
    // Unexpected driver errors preserve owners and throw; callers may retry. The
    // destructor fails closed if an explicit/retried drain cannot establish safety.
    [[nodiscard]] EVulkanSubmissionShutdown Shutdown();

private:
    [[nodiscard]] VkSemaphore CreateTimelineSemaphore() const;
    [[nodiscard]] std::uint64_t GetCompletedValueLocked() const;

private:
    const VulkanDevice& m_device;
    VkDevice m_handle = VK_NULL_HANDLE;
    VkSemaphore m_graphicsTimeline = VK_NULL_HANDLE;
    const std::uint64_t m_queueEpoch;
    std::uint64_t m_nextGraphicsValue = 1;
    std::unique_ptr<NGraphics::NBackend::SubmissionRetirementQueue> m_retirements;
    mutable std::atomic<bool> m_deviceLost = false;
    bool m_shutdown = false;
    bool m_drained = false;
};

} // namespace NVulkan

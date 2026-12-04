#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include <vulkan.h>

#include <GraphicsEngine/graphics/vulkan/device.h>
#include <GraphicsEngine/graphics/vulkan/submission_manager.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>
#include <GraphicsEngine/lib/thread/task/task_system.h>

namespace NVulkan {

class VulkanComputeRecording;
class VulkanResourceStateTracker;

struct VulkanFrameContextAcquire {
    std::uint64_t FrameIndex = 0;
    std::size_t FrameSlotIndex = 0;
};

enum class EVulkanFrameContextState {
    FREE,
    ACQUIRED,
    IN_FLIGHT,
};

// Invocation-local view. Do not retain the view or access its pool outside the callback.
class VulkanWorkerContext final: public NCommon::NonTransferable {
public:
    [[nodiscard]] VkCommandPool GetCommandPool() const;
    // Reuses slot-local secondary buffers after exact GPU completion and whole-pool reset.
    [[nodiscard]] VkCommandBuffer AcquireSecondaryCommandBuffer();

    [[nodiscard]] NCommon::WorkerIndex GetWorkerIndex() const noexcept;
    [[nodiscard]] std::uint64_t GetFrameIndex() const noexcept;
    [[nodiscard]] std::size_t GetFrameSlotIndex() const noexcept;

private:
    VulkanWorkerContext(const NCommon::TaskSystem& system,
                        const NCommon::TaskContext& task,
                        VkDevice device,
                        VkCommandPool pool,
                        std::vector<VkCommandBuffer>& secondaryBuffers,
                        std::size_t& nextSecondary,
                        VulkanFrameContextAcquire frame) noexcept;

    const NCommon::TaskSystem& m_system;
    const NCommon::TaskContext& m_task;
    VkDevice m_device;
    VkCommandPool m_pool;
    std::vector<VkCommandBuffer>& m_secondaryBuffers;
    std::size_t& m_nextSecondary;
    VulkanFrameContextAcquire m_frame;

    friend class VulkanFrameContext;
};

class VulkanFrameContext final: public NCommon::NonTransferable {
public:
    ~VulkanFrameContext();

    [[nodiscard]] std::uint64_t GetFrameIndex() const noexcept;

    [[nodiscard]] std::size_t GetFrameSlotIndex() const noexcept;

    [[nodiscard]] VkCommandPool GetCommandPool() const noexcept;

    [[nodiscard]] EVulkanFrameContextState GetState() const noexcept;

    [[nodiscard]] std::optional<std::uint64_t> GetCompletionValue() const noexcept;

    [[nodiscard]] std::size_t GetWorkerCount() const noexcept;

private:
    VulkanFrameContext(VkDevice device,
                       std::size_t frameSlotIndex,
                       std::uint32_t queueFamilyIndex,
                       const NCommon::TaskSystem* tasks);

    void WithWorkerContext(std::uint64_t frameIndex,
                           NCommon::TaskContext& task,
                           const std::function<void(VulkanWorkerContext&)>& record,
                           bool compute = false);

    void Acquire(std::uint64_t frameIndex);

    void MarkSubmitted(std::uint64_t completionValue);

    void ReleaseCompleted() noexcept;

    [[nodiscard]] bool IsInFlight() const noexcept;

    [[nodiscard]] bool MatchesFrame(std::uint64_t frameIndex) const noexcept;

private:
    struct WorkerState;
    mutable std::mutex m_mutex;
    const NCommon::TaskSystem* m_tasks = nullptr;
    std::vector<std::unique_ptr<WorkerState>> m_workers;
    std::size_t m_activeWorkers = 0;
    bool m_computeActive = false;
    VkDevice m_device = VK_NULL_HANDLE;
    std::size_t m_frameSlotIndex = 0;
    std::uint64_t m_frameIndex = 0;
    VkCommandPool m_commandPool = VK_NULL_HANDLE;
    VkCommandBuffer m_computePrimary = VK_NULL_HANDLE;
    EVulkanFrameContextState m_state = EVulkanFrameContextState::FREE;
    std::optional<std::uint64_t> m_completionValue;

    friend class VulkanFrameContextRing;
};

class VulkanFrameContextRing final: public NCommon::NonTransferable {
public:
    using CompletionQuery = std::function<bool(std::uint64_t)>;
    enum class EComputeLane {
        OWNER,
        WORKER
    };

    VulkanFrameContextRing(const VulkanDevice& device, std::size_t maxActiveFrames);

    // The scheduler must outlive the ring; CPU recording tasks must finish before destruction.
    VulkanFrameContextRing(const VulkanDevice& device, std::size_t maxActiveFrames, const NCommon::TaskSystem& tasks);

    // Both scheduler (if provided) and this exact timeline owner must outlive the ring.
    VulkanFrameContextRing(VulkanSubmissionManager& submissions,
                           std::size_t maxActiveFrames,
                           NCommon::TaskSystem* tasks = nullptr);

    ~VulkanFrameContextRing();

    [[nodiscard]] std::size_t GetSize() const noexcept;

    [[nodiscard]] VulkanFrameContext* TryAcquire(VulkanFrameContextAcquire acquire, const CompletionQuery& isCompleted);

    [[nodiscard]] VulkanFrameContext& Get(VulkanFrameContextAcquire acquire);

    void MarkSubmitted(VulkanFrameContextAcquire acquire, std::uint64_t completionValue);

    void ReleaseAcquired(VulkanFrameContextAcquire acquire);

    // Owner lane only; recording and state tracker access are externally serialized. Acquired
    // primary command buffer is discarded on recording failure; acceptance publishes states
    // and existing queue retirement owns the referenced native representations.
    [[nodiscard]] VulkanQueueCompletion
    SubmitComputeRecording(VulkanFrameContextAcquire acquire,
                           VulkanSubmissionManager& submissions,
                           VulkanResourceStateTracker& states,
                           const std::function<void(VulkanComputeRecording&)>& record,
                           const std::vector<VkSemaphoreSubmitInfo>& waits = {},
                           EComputeLane lane = EComputeLane::OWNER);

    void WithWorkerContext(VulkanFrameContextAcquire acquire,
                           NCommon::TaskContext& task,
                           const std::function<void(VulkanWorkerContext&)>& record);

private:
    VulkanFrameContextRing(const VulkanDevice& device,
                           std::size_t maxActiveFrames,
                           const NCommon::TaskSystem* tasks,
                           VulkanSubmissionManager* computeSubmissions = nullptr);
    [[nodiscard]] VulkanFrameContext& GetBySlot(std::size_t frameSlotIndex);
    void EnsureComputeOwnerLane() const;

private:
    VkDevice m_device = VK_NULL_HANDLE;
    const VulkanDevice& m_deviceOwner;
    VulkanSubmissionManager* const m_computeSubmissions;
    NCommon::TaskSystem* m_computeTasks = nullptr;
    const std::thread::id m_ownerLane = std::this_thread::get_id();
    std::uint32_t m_graphicsQueueFamily = 0;
    std::vector<std::unique_ptr<VulkanFrameContext>> m_contexts;
};

} // namespace NVulkan

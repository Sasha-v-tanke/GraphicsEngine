#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <GraphicsEngine/graphics/completion_set.h>
#include <GraphicsEngine/graphics/vulkan/frame_context.h>
#include <GraphicsEngine/graphics/vulkan/submission_manager.h>
#include <GraphicsEngine/graphics/vulkan/swapchain.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NGraphics::NBackend {
class PresentationBackend;
}

namespace NVulkan {

enum class EVulkanClearPresentStatus {
    PRESENTED,
    NOT_READY,
    OUT_OF_DATE,
    SUSPENDED,
};

struct VulkanClearPresentResult {
    EVulkanClearPresentStatus Status = EVulkanClearPresentStatus::NOT_READY;
    std::optional<VulkanQueueCompletion> Completion;
};

struct VulkanFrameCompletionEvent {
    std::uint64_t FrameIndex = 0;
    VulkanQueueCompletion Completion;
};

class VulkanClearPresentPath final: public NCommon::NonTransferable {
public:
    VulkanClearPresentPath(const VulkanDevice& device, VulkanSwapchain& swapchain, std::size_t maxActiveFrames);

    // The external scheduler outlives this path. All recording must join before Render returns.
    VulkanClearPresentPath(const VulkanDevice& device,
                           VulkanSwapchain& swapchain,
                           std::size_t maxActiveFrames,
                           const NCommon::TaskSystem& tasks);

    ~VulkanClearPresentPath();

    // Valid only during the acquired frame's recording callback; no WSI/submit access from workers.
    void WithWorkerContext(VulkanFrameContextAcquire frame,
                           NCommon::TaskContext& task,
                           const std::function<void(VulkanWorkerContext&)>& record);

    void SetFramebufferSize(NWindow::WindowSize framebufferSize) noexcept;

    // Retries before submission consume no frame. OUT_OF_DATE may carry an accepted GPU completion.
    // onSubmitted runs immediately after native submit, before fallible bookkeeping/present; it must not throw.
    // Optional record replaces clear recording after acquire; it must begin/end the primary command
    // buffer, transition the acquired image to Present, and keep every referenced object alive through completion.
    // Throwing fails the path closed. Backend integration only; never a user rendering callback.
    // The caller must retain that completion if Render subsequently throws, and stop using the failed path.
    // resourceUses is captured after record returns, before native submission. A recording
    // callback may append owners to the caller's vector; accepted submissions retain them
    // independently of the caller and release them during owner-lane completion collection.
    [[nodiscard]] VulkanClearPresentResult
    Render(std::uint64_t frameIndex,
           VkClearColorValue clearColor,
           const std::function<void(VulkanQueueCompletion)>& onSubmitted = {},
           const std::function<void(VkCommandBuffer, VkImage, VkImageView, const VulkanSwapchainPlan&)>& record = {},
           const std::vector<std::shared_ptr<const void>>& resourceUses = {});

    [[nodiscard]] bool IsCompleted(VulkanQueueCompletion completion) const;
    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(VulkanQueueCompletion completion) const;
    [[nodiscard]] NGraphics::ESubmissionDrainStatus DrainSubmissions();

    [[nodiscard]] std::vector<VulkanFrameCompletionEvent> PollCompletedFrames();

private:
    VulkanClearPresentPath(const VulkanDevice& device,
                           VulkanSwapchain& swapchain,
                           std::size_t maxActiveFrames,
                           const NCommon::TaskSystem* tasks);
    struct FrameResources;

    [[nodiscard]] bool TryRecreateSwapchain();
    void ReleaseRetiredIfCompleted();

    [[nodiscard]] FrameResources& GetFrameResources(VulkanFrameContext& context);

    void
    RecordClear(VkCommandBuffer commandBuffer, VkImage image, VkImageView view, VkClearColorValue clearColor) const;

private:
    friend class NGraphics::NBackend::PresentationBackend;

    const VulkanDevice& m_device;
    VulkanSwapchain& m_swapchain;
    VulkanSubmissionManager m_submissions;
    VulkanFrameContextRing m_frames;
    std::vector<std::unique_ptr<FrameResources>> m_frameResources;
    std::vector<std::unique_ptr<FrameResources>> m_presentResources;
    std::vector<std::vector<std::unique_ptr<FrameResources>>> m_retiredPresentResources;
    std::optional<std::uint32_t> m_firstPresentedImage;
    std::deque<VulkanFrameCompletionEvent> m_pendingCompletions;
    NWindow::WindowSize m_framebufferSize;
    std::optional<VulkanQueueCompletion> m_lastSubmission;
    std::optional<VulkanQueueCompletion> m_retirementCompletion;
    bool m_recreationRequested = false;
    bool m_failed = false;
};

} // namespace NVulkan

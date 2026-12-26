#include "../clear_present_path.h"

#include <exception>
#include <optional>
#include <string_view>

#include <GraphicsEngine/graphics/vulkan/resource_state.h>
#include <graphics/vulkan/command/rendering_scope.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NVulkan {

namespace {

std::string_view GetVkResultName(VkResult result) {
    switch (result) {
    case VK_SUCCESS:
        return "VK_SUCCESS";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
        return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    default:
        return "VK_RESULT_UNKNOWN";
    }
}

VkSemaphore CreateSemaphore(VkDevice device) {
    VkSemaphoreCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    const VkResult result = vkCreateSemaphore(device, &createInfo, nullptr, &semaphore);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to create Vulkan frame semaphore: {}",
                              GetVkResultName(result));
    }
    return semaphore;
}

VkCommandBuffer AllocateCommandBuffer(VkDevice device, VkCommandPool commandPool) {
    VkCommandBufferAllocateInfo allocateInfo{};
    allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocateInfo.commandPool = commandPool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    const VkResult result = vkAllocateCommandBuffers(device, &allocateInfo, &commandBuffer);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to allocate Vulkan frame command buffer: {}",
                              GetVkResultName(result));
    }
    return commandBuffer;
}

VkImageSubresourceRange ColorRange() {
    return {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
    };
}

} // namespace

struct VulkanClearPresentPath::FrameResources {
    VkDevice Device = VK_NULL_HANDLE;
    VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
    VkSemaphore ImageAvailable = VK_NULL_HANDLE;
    VkSemaphore PresentReady = VK_NULL_HANDLE;

    ~FrameResources() {
        if (ImageAvailable != VK_NULL_HANDLE) {
            vkDestroySemaphore(Device, ImageAvailable, nullptr);
        }
        if (PresentReady != VK_NULL_HANDLE) {
            vkDestroySemaphore(Device, PresentReady, nullptr);
        }
    }
};

VulkanClearPresentPath::VulkanClearPresentPath(const VulkanDevice& device,
                                               VulkanSwapchain& swapchain,
                                               std::size_t maxActiveFrames)
    : VulkanClearPresentPath(device, swapchain, maxActiveFrames, nullptr) {
}

VulkanClearPresentPath::VulkanClearPresentPath(const VulkanDevice& device,
                                               VulkanSwapchain& swapchain,
                                               std::size_t maxActiveFrames,
                                               const NCommon::TaskSystem& tasks)
    : VulkanClearPresentPath(device, swapchain, maxActiveFrames, &tasks) {
}

VulkanClearPresentPath::VulkanClearPresentPath(const VulkanDevice& device,
                                               VulkanSwapchain& swapchain,
                                               std::size_t maxActiveFrames,
                                               const NCommon::TaskSystem* tasks)
    : m_device(device)
    , m_swapchain(swapchain)
    , m_submissions(device)
    , m_frames(tasks ? VulkanFrameContextRing(device, maxActiveFrames, *tasks)
                     : VulkanFrameContextRing(device, maxActiveFrames))
    , m_frameResources(maxActiveFrames)
    , m_presentResources(swapchain.GetImages().size())
    , m_framebufferSize{.Width = static_cast<int>(swapchain.GetPlan().Extent.width),
                        .Height = static_cast<int>(swapchain.GetPlan().Extent.height)} {
}

void VulkanClearPresentPath::WithWorkerContext(VulkanFrameContextAcquire frame,
                                               NCommon::TaskContext& task,
                                               const std::function<void(VulkanWorkerContext&)>& record) {
    m_frames.WithWorkerContext(frame, task, record);
}

VulkanClearPresentPath::~VulkanClearPresentPath() {
    if (m_device.GetHandle() != VK_NULL_HANDLE) {
        const VkResult result = vkDeviceWaitIdle(m_device.GetHandle());
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
            // Frame command pools and WSI dependencies must not disappear after an unproven drain.
            std::terminate();
        }
        static_cast<void>(m_submissions.Shutdown());
    }
}

void VulkanClearPresentPath::SetFramebufferSize(NWindow::WindowSize framebufferSize) noexcept {
    if (framebufferSize.Width != m_framebufferSize.Width || framebufferSize.Height != m_framebufferSize.Height) {
        m_framebufferSize = framebufferSize;
        m_recreationRequested = true;
    }
}

bool VulkanClearPresentPath::TryRecreateSwapchain() {
    if (m_lastSubmission.has_value() && !m_submissions.IsCompleted(*m_lastSubmission)) {
        return false;
    }
    m_retiredPresentResources.reserve(m_retiredPresentResources.size() + 1);
    m_swapchain.Recreate(m_framebufferSize);
    m_retiredPresentResources.push_back(std::move(m_presentResources));
    m_presentResources.resize(m_swapchain.GetImages().size());
    m_firstPresentedImage.reset();
    m_retirementCompletion.reset();
    m_recreationRequested = m_swapchain.IsSuspended();
    return true;
}

void VulkanClearPresentPath::ReleaseRetiredIfCompleted() {
    if (m_retirementCompletion.has_value() && m_submissions.IsCompleted(*m_retirementCompletion)) {
        m_retiredPresentResources.clear();
        m_swapchain.ReleaseRetired();
        m_retirementCompletion.reset();
    }
}

bool VulkanClearPresentPath::IsCompleted(VulkanQueueCompletion completion) const {
    return m_submissions.IsCompleted(completion);
}

NGraphics::ECompletionStatus VulkanClearPresentPath::GetCompletionStatus(VulkanQueueCompletion completion) const {
    return m_submissions.GetCompletionStatus(completion);
}

NGraphics::ESubmissionDrainStatus VulkanClearPresentPath::DrainSubmissions() {
    return m_submissions.Shutdown() == EVulkanSubmissionShutdown::DEVICE_LOST
                 ? NGraphics::ESubmissionDrainStatus::DEVICE_LOST
                 : NGraphics::ESubmissionDrainStatus::DRAINED;
}

VulkanClearPresentResult VulkanClearPresentPath::Render(
        std::uint64_t frameIndex,
        VkClearColorValue clearColor,
        const std::function<void(VulkanQueueCompletion)>& onSubmitted,
        const std::function<void(VkCommandBuffer, VkImage, VkImageView, const VulkanSwapchainPlan&)>& record,
        const std::vector<std::shared_ptr<const void>>& resourceUses) {
    if (m_failed) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Vulkan clear/present path requires shutdown after failure");
    }
    // Suspension preserves the previous swapchain and its in-flight WSI uses without consuming a frame.
    if (m_framebufferSize.Width <= 0 || m_framebufferSize.Height <= 0) {
        m_swapchain.Recreate(m_framebufferSize);
        m_recreationRequested = true;
        return {.Status = EVulkanClearPresentStatus::SUSPENDED, .Completion = {}};
    }
    try {
        ReleaseRetiredIfCompleted();
        if (m_recreationRequested && !TryRecreateSwapchain()) {
            return {.Status = EVulkanClearPresentStatus::NOT_READY, .Completion = {}};
        }
    } catch (...) {
        m_failed = true;
        throw;
    }
    if (m_swapchain.IsSuspended()) {
        return {.Status = EVulkanClearPresentStatus::SUSPENDED, .Completion = {}};
    }

    // The native ring checks the exact previous timeline value before resetting this slot's command pool.
    const VulkanFrameContextAcquire acquire{
            .FrameIndex = frameIndex,
            .FrameSlotIndex = static_cast<std::size_t>(frameIndex % m_frames.GetSize()),
    };
    VulkanFrameContext* const context = m_frames.TryAcquire(acquire, [this](std::uint64_t value) {
        return m_submissions.IsCompleted({.Value = value});
    });
    if (context == nullptr) {
        return {.Status = EVulkanClearPresentStatus::NOT_READY, .Completion = {}};
    }

    bool submitted = false;
    bool reservedEvent = false;
    try {
        FrameResources& resources = GetFrameResources(*context);
        const VulkanSwapchainAcquireResult acquired =
                m_swapchain.AcquireNextImage(resources.ImageAvailable, VK_NULL_HANDLE, 0);
        if (acquired.Status == EVulkanSwapchainAcquireStatus::OUT_OF_DATE) {
            m_recreationRequested = true;
            m_frames.ReleaseAcquired(acquire);
            return {.Status = EVulkanClearPresentStatus::OUT_OF_DATE, .Completion = {}};
        }
        if (acquired.Status == EVulkanSwapchainAcquireStatus::SUSPENDED) {
            m_frames.ReleaseAcquired(acquire);
            return {.Status = EVulkanClearPresentStatus::SUSPENDED, .Completion = {}};
        }
        if (acquired.Status != EVulkanSwapchainAcquireStatus::ACQUIRED &&
            acquired.Status != EVulkanSwapchainAcquireStatus::SUBOPTIMAL) {
            m_frames.ReleaseAcquired(acquire);
            return {.Status = EVulkanClearPresentStatus::NOT_READY, .Completion = {}};
        }

        // WSI wait semaphores belong to acquired images; GPU timeline completion alone cannot retire them.
        std::unique_ptr<FrameResources>& presentResources = m_presentResources[acquired.ImageIndex];
        if (presentResources == nullptr) {
            auto created = std::make_unique<FrameResources>();
            created->Device = m_device.GetHandle();
            created->PresentReady = CreateSemaphore(m_device.GetHandle());
            presentResources = std::move(created);
        }
        if (record) {
            record(resources.CommandBuffer,
                   m_swapchain.GetImages()[acquired.ImageIndex].Handle,
                   m_swapchain.GetImages()[acquired.ImageIndex].View,
                   m_swapchain.GetPlan());
        } else {
            RecordClear(resources.CommandBuffer,
                        m_swapchain.GetImages()[acquired.ImageIndex].Handle,
                        m_swapchain.GetImages()[acquired.ImageIndex].View,
                        clearColor);
        }
        VkSemaphoreSubmitInfo waitSemaphore{};
        waitSemaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitSemaphore.semaphore = resources.ImageAvailable;
        waitSemaphore.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfo commandBuffer{};
        commandBuffer.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        commandBuffer.commandBuffer = resources.CommandBuffer;
        VkSemaphoreSubmitInfo signalSemaphore{};
        signalSemaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signalSemaphore.semaphore = presentResources->PresentReady;
        signalSemaphore.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        const std::vector<VkSemaphore> presentWaits{presentResources->PresentReady};
        m_pendingCompletions.push_back({.FrameIndex = frameIndex, .Completion = {}});
        reservedEvent = true;
        const VulkanQueueCompletion completion = m_submissions.SubmitGraphics({
                .WaitSemaphores = {waitSemaphore},
                .CommandBuffers = {commandBuffer},
                .SignalSemaphores = {signalSemaphore},
                .ResourceUses = resourceUses,
        });
        submitted = true;
        m_lastSubmission = completion;
        m_pendingCompletions.back().Completion = completion;
        // Publish ownership before any fallible bookkeeping or presentation operation.
        if (onSubmitted) {
            onSubmitted(completion);
        }
        if (m_firstPresentedImage == acquired.ImageIndex && !m_retiredPresentResources.empty() &&
            !m_retirementCompletion.has_value()) {
            m_retirementCompletion = completion;
        }
        m_frames.MarkSubmitted(acquire, completion.Value);

        const VulkanLockedQueue presentQueue = m_device.LockPresentQueue();
        const EVulkanSwapchainPresentStatus present =
                m_swapchain.Present(presentQueue, acquired.ImageIndex, presentWaits);
        if (!m_firstPresentedImage.has_value() && (present == EVulkanSwapchainPresentStatus::PRESENTED ||
                                                   present == EVulkanSwapchainPresentStatus::SUBOPTIMAL)) {
            m_firstPresentedImage = acquired.ImageIndex;
        }
        m_recreationRequested = acquired.Status == EVulkanSwapchainAcquireStatus::SUBOPTIMAL ||
                                present == EVulkanSwapchainPresentStatus::SUBOPTIMAL ||
                                present == EVulkanSwapchainPresentStatus::OUT_OF_DATE;
        // OUT_OF_DATE after submit still returns the token that pins the runtime frame storage.
        return {
                .Status = present == EVulkanSwapchainPresentStatus::OUT_OF_DATE ? EVulkanClearPresentStatus::OUT_OF_DATE
                                                                                : EVulkanClearPresentStatus::PRESENTED,
                .Completion = completion,
        };
    } catch (...) {
        m_failed = true;
        if (!submitted) {
            if (reservedEvent) {
                m_pendingCompletions.pop_back();
            }
            m_frames.ReleaseAcquired(acquire);
        }
        throw;
    }
}

std::vector<VulkanFrameCompletionEvent> VulkanClearPresentPath::PollCompletedFrames() {
    m_submissions.ReleaseCompleted();
    ReleaseRetiredIfCompleted();
    std::vector<VulkanFrameCompletionEvent> completed;
    while (!m_pendingCompletions.empty() && m_submissions.IsCompleted(m_pendingCompletions.front().Completion)) {
        completed.push_back(m_pendingCompletions.front());
        m_pendingCompletions.pop_front();
    }
    return completed;
}

VulkanClearPresentPath::FrameResources& VulkanClearPresentPath::GetFrameResources(VulkanFrameContext& context) {
    std::unique_ptr<FrameResources>& resources = m_frameResources[context.GetFrameSlotIndex()];
    if (resources == nullptr) {
        auto created = std::make_unique<FrameResources>();
        created->Device = m_device.GetHandle();
        created->CommandBuffer = AllocateCommandBuffer(m_device.GetHandle(), context.GetCommandPool());
        created->ImageAvailable = CreateSemaphore(m_device.GetHandle());
        resources = std::move(created);
    }
    return *resources;
}

void VulkanClearPresentPath::RecordClear(VkCommandBuffer commandBuffer,
                                         VkImage image,
                                         VkImageView view,
                                         VkClearColorValue clearColor) const {
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = vkBeginCommandBuffer(commandBuffer, &beginInfo);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to begin Vulkan frame command buffer: {}",
                              GetVkResultName(result));
    }

    VulkanResourceStateTracker tracker;
    tracker.ImportImage(image, ColorRange(), MakeVulkanImageState(EVulkanResourceUsage::Undefined));
    const std::optional<VkImageMemoryBarrier2> colorBarrier = tracker.TransitionImage({
            .Image = image,
            .Usage = EVulkanResourceUsage::ColorAttachmentWrite,
            .SubresourceRange = ColorRange(),
    });
    RecordVulkanResourceBarrier(commandBuffer, *colorBarrier);
    const VulkanColorAttachment attachment{.View = view, .Clear = clearColor};
    {
        const VulkanRenderingScope rendering{commandBuffer,
                                             {{0, 0}, m_swapchain.GetPlan().Extent},
                                             std::span{&attachment, 1}};
    }

    const std::optional<VkImageMemoryBarrier2> presentBarrier = tracker.TransitionImage({
            .Image = image,
            .Usage = EVulkanResourceUsage::Present,
            .SubresourceRange = ColorRange(),
    });
    RecordVulkanResourceBarrier(commandBuffer, *presentBarrier);
    result = vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to end Vulkan frame command buffer: {}",
                              GetVkResultName(result));
    }
}

} // namespace NVulkan

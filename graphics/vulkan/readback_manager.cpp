// clang-format off
#include "readback_manager.h"
#include "external/vma/detail/vma_config.h"
// clang-format on

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

// clang-format off
#include <vulkan.h>
#include <vk_mem_alloc.h>
// clang-format on

#include <graphics/backend/completion_access.h>
#include <graphics/backend/readback_access.h>
#include <graphics/backend/readback_state.h>
#include <graphics/graphics.h>
#include <graphics/vulkan/memory.h>
#include <graphics/vulkan/resource_state.h>
#include <graphics/vulkan/submission_manager.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NVulkan {

namespace {

void RequireSuccess(VkResult result, const char* action) {
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to {} for Vulkan readback: {}",
                              action,
                              static_cast<int>(result));
    }
}

std::uint64_t GetTexelSize(NGraphics::EImageFormat format) {
    switch (format) {
    case NGraphics::EImageFormat::R8_UNORM:
        return 1;
    case NGraphics::EImageFormat::RG8_UNORM:
        return 2;
    case NGraphics::EImageFormat::RGBA8_UNORM:
    case NGraphics::EImageFormat::BGRA8_UNORM:
    case NGraphics::EImageFormat::D32_FLOAT:
        return 4;
    case NGraphics::EImageFormat::BC1_RGBA_UNORM:
        break;
    }
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Unsupported Vulkan readback image format");
}

} // namespace

struct VulkanReadbackManager::CommandPool {
    VkDevice Device = VK_NULL_HANDLE;
    VkCommandPool Handle = VK_NULL_HANDLE;
    std::uint32_t QueueFamily = VK_QUEUE_FAMILY_IGNORED;

    ~CommandPool() {
        if (Handle != VK_NULL_HANDLE) {
            vkDestroyCommandPool(Device, Handle, nullptr);
        }
    }
};

struct VulkanReadbackManager::Job {
    std::shared_ptr<CommandPool> Pool;
    VulkanBufferAllocation Staging;
    const void* Mapped = nullptr;
    VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;

    ~Job() {
        if (CommandBuffer != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(Pool->Device, Pool->Handle, 1, &CommandBuffer);
        }
    }
};

struct VulkanReadbackManager::PendingReadback {
    std::shared_ptr<Job> Work;
    std::shared_ptr<NGraphics::NBackend::ReadbackState> Result;
    NGraphics::CompletionSet Completion;
};

VulkanReadbackManager::VulkanReadbackManager(VulkanMemoryAllocator& allocator,
                                             VulkanSubmissionManager& submissions,
                                             const IVulkanReadbackBackend& backend,
                                             std::uint64_t maxPendingBytes)
    : m_allocator(allocator)
    , m_submissions(submissions)
    , m_backend(backend)
    , m_maxPendingBytes(maxPendingBytes)
    , m_completionOwner(NGraphics::NBackend::CompletionAccess::NewOwner())
    , m_ownerThread(std::this_thread::get_id()) {
    if (&allocator.GetDevice() != &submissions.GetDevice() || maxPendingBytes == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan readback manager configuration");
    }
    VmaAllocatorInfo allocatorInfo{};
    vmaGetAllocatorInfo(allocator.GetHandle(), &allocatorInfo);
    VkPhysicalDeviceMaintenance4Properties maintenance{};
    maintenance.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &maintenance;
    vkGetPhysicalDeviceProperties2(allocatorInfo.physicalDevice, &properties);
    m_maxBufferBytes = maintenance.maxBufferSize;

    m_commandPool = std::make_shared<CommandPool>();
    m_commandPool->Device = allocator.GetDevice().GetHandle();
    m_commandPool->QueueFamily = allocator.GetDevice().LockGraphicsQueue().GetFamilyIndex();
    const VkCommandPoolCreateInfo poolInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = m_commandPool->QueueFamily,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    RequireSuccess(vkCreateCommandPool(m_commandPool->Device, &poolInfo, nullptr, &pool), "create command pool");
    m_commandPool->Handle = pool;
}

VulkanReadbackManager::~VulkanReadbackManager() {
    for (const PendingReadback& pending: m_pending) {
        pending.Result->Fail(NGraphics::EReadbackStatus::CANCELLED);
    }
}

void VulkanReadbackManager::CheckOwner() const {
    if (std::this_thread::get_id() != m_ownerThread) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Vulkan readback requires its graphics owner thread");
    }
}

void VulkanReadbackManager::CheckSourceEpoch(const NGraphics::Graphics& graphics) const {
    const std::uint64_t deviceEpoch = m_allocator.GetDevice().GetGraphicsCapabilities().DeviceEpoch;
    if (deviceEpoch == 0 || graphics.GetCapabilities().DeviceEpoch != deviceEpoch ||
        m_backend.GetCapabilities().DeviceEpoch != deviceEpoch ||
        m_backend.GetReadbackQueueEpoch() != m_submissions.GetQueueEpoch()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Stale or foreign Vulkan readback device or queue epoch");
    }
}

template<typename Record>
NGraphics::ReadbackOperation VulkanReadbackManager::Submit(std::uint64_t sizeBytes,
                                                           std::shared_ptr<const void> source,
                                                           NCommon::ResourceUseRecord resourceUse,
                                                           Record record) {
    if (sizeBytes > m_maxBufferBytes || sizeBytes > m_maxPendingBytes ||
        sizeBytes > std::vector<std::byte>{}.max_size()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan readback exceeds maximum payload size");
    }

    Poll();
    if (m_submissions.IsDeviceLost()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Vulkan readback device was lost");
    }
    if (sizeBytes > m_maxPendingBytes - m_pendingBytes) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_READY, "Vulkan readback pending byte budget is exhausted");
    }

    const std::shared_ptr<Job> work = std::make_shared<Job>();
    work->Pool = m_commandPool;
    work->Staging =
            CreateVulkanBuffer(m_allocator,
                               {
                                       .SizeBytes = sizeBytes,
                                       .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::TransferDestination),
                                       .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::CpuRead),
                                       .Lifetime = NGraphics::EBufferLifetime::FrameLocal,
                               });
    VulkanResourceStateTracker& states = m_allocator.GetResourceStates();
    states.ForgetBuffer(work->Staging.GetBuffer());
    work->Mapped = work->Staging.Map();

    const VkCommandBufferAllocateInfo allocateInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .pNext = nullptr,
            .commandPool = m_commandPool->Handle,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
    };
    VkCommandBuffer command = VK_NULL_HANDLE;
    RequireSuccess(vkAllocateCommandBuffers(m_commandPool->Device, &allocateInfo, &command), "allocate command buffer");
    work->CommandBuffer = command;

    const std::shared_ptr<NGraphics::NBackend::ReadbackState> result =
            std::make_shared<NGraphics::NBackend::ReadbackState>();
    NGraphics::ReadbackOperation operation = result->MakeOperation();
    m_pending.push_back({.Work = work, .Result = result, .Completion = {}});
    try {
        const VkCommandBufferBeginInfo beginInfo{
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .pNext = nullptr,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                .pInheritanceInfo = nullptr,
        };
        RequireSuccess(vkBeginCommandBuffer(command, &beginInfo), "begin command buffer");

        VulkanResourceStateTracker::Transaction transaction = states.BeginTransaction();
        VkBuffer staging = work->Staging.GetBuffer();
        // VMA can bind staging to memory previously written through a different
        // buffer. Order those writes before copying into the recycled memory.
        const VkMemoryBarrier2 reuseBarrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .pNext = nullptr,
                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        };
        VkDependencyInfo reuseDependency{};
        reuseDependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        reuseDependency.memoryBarrierCount = 1;
        reuseDependency.pMemoryBarriers = &reuseBarrier;
        vkCmdPipelineBarrier2(command, &reuseDependency);
        record(states, command, staging);

        const VkBufferMemoryBarrier2 hostBarrier{
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                .pNext = nullptr,
                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = staging,
                .offset = 0,
                .size = sizeBytes,
        };
        RecordVulkanResourceBarrier(command, hostBarrier);
        RequireSuccess(vkEndCommandBuffer(command), "end command buffer");

        VulkanQueueSubmitInfo submission{
                .WaitSemaphores = {},
                .CommandBuffers = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                    .pNext = nullptr,
                                    .commandBuffer = command,
                                    .deviceMask = 0}},
                .SignalSemaphores = {},
                .ResourceUses = {work, std::move(source)},
        };
        if (resourceUse.IsValid()) {
            submission.ResourceUses.push_back(
                    std::make_shared<const NCommon::ResourceUseRecord>(std::move(resourceUse)));
        }
        VulkanQueueCompletion completion;
        try {
            completion = m_submissions.SubmitGraphics(submission);
        } catch (...) {
            if (m_submissions.IsDeviceLost()) {
                // Device loss can retire earlier resources during SubmitGraphics.
                // Restoring the snapshot would resurrect their tracker entries.
                transaction.Commit();
            }
            throw;
        }

        // Capture the exact queue point without allocating after native acceptance.
        m_pending.back().Completion =
                NGraphics::CompletionSet{NGraphics::NBackend::CompletionAccess::Make(m_completionOwner,
                                                                                     completion.Value,
                                                                                     1,
                                                                                     m_submissions.GetQueueEpoch())};
        m_pendingBytes += sizeBytes;
        transaction.Commit();
    } catch (...) {
        m_pending.pop_back();
        throw;
    }
    return operation;
}

NGraphics::ReadbackOperation VulkanReadbackManager::ReadBuffer(const NGraphics::Graphics& graphics,
                                                               NGraphics::BufferHandle handle,
                                                               NGraphics::BufferReadbackRange range,
                                                               NCommon::ResourceUseRecord resourceUse) {
    CheckOwner();
    const std::uint64_t id = NGraphics::NBackend::ReadbackAccess::ResolveBuffer(graphics, m_backend, handle);
    CheckSourceEpoch(graphics);
    const VulkanBufferAllocation& source = m_backend.GetReadbackBuffer(id);
    if (!source.BelongsTo(m_allocator) || (source.GetUsage() & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) == 0 ||
        range.SizeBytes == 0 || range.OffsetBytes > source.GetSizeBytes() ||
        range.SizeBytes > source.GetSizeBytes() - range.OffsetBytes) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan readback buffer or range");
    }

    VkBuffer buffer = source.GetBuffer();
    m_allocator.GetResourceStates().ValidateBufferReadback(buffer,
                                                           range.OffsetBytes,
                                                           range.SizeBytes,
                                                           m_commandPool->QueueFamily);
    return Submit(range.SizeBytes,
                  source.GetRetentionToken(),
                  std::move(resourceUse),
                  [buffer, range](VulkanResourceStateTracker& states, VkCommandBuffer command, VkBuffer staging) {
                      for (const VkBufferMemoryBarrier2& barrier: states.TransitionBufferRanges({
                                   .Buffer = buffer,
                                   .Offset = range.OffsetBytes,
                                   .Size = range.SizeBytes,
                                   .Usage = EVulkanResourceUsage::TransferRead,
                           })) {
                          RecordVulkanResourceBarrier(command, barrier);
                      }
                      const VkBufferCopy copy{.srcOffset = range.OffsetBytes, .dstOffset = 0, .size = range.SizeBytes};
                      vkCmdCopyBuffer(command, buffer, staging, 1, &copy);
                  });
}

NGraphics::ReadbackOperation VulkanReadbackManager::ReadImage(const NGraphics::Graphics& graphics,
                                                              NGraphics::ImageHandle handle,
                                                              NGraphics::ImageReadbackSubresource subresource,
                                                              NCommon::ResourceUseRecord resourceUse) {
    CheckOwner();
    const std::uint64_t id = NGraphics::NBackend::ReadbackAccess::ResolveImage(graphics, m_backend, handle);
    CheckSourceEpoch(graphics);
    const VulkanImageAllocation& source = m_backend.GetReadbackImage(id);
    const NGraphics::ImageDescriptor& descriptor = source.GetDescriptor();
    if (!source.BelongsTo(m_allocator) || (source.GetUsage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0 ||
        subresource.MipLevel >= descriptor.MipLevels || subresource.MipLevel >= 32 ||
        subresource.ArrayLayer >= descriptor.ArrayLayers || descriptor.Extent.Width == 0 ||
        descriptor.Extent.Height == 0 || descriptor.Extent.Depth != 1) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan readback image or subresource");
    }

    const std::uint32_t width = std::max(1U, descriptor.Extent.Width >> subresource.MipLevel);
    const std::uint32_t height = std::max(1U, descriptor.Extent.Height >> subresource.MipLevel);
    const std::uint64_t texels = static_cast<std::uint64_t>(width) * height;
    const std::uint64_t texelSize = GetTexelSize(descriptor.Format);
    if (texels > std::numeric_limits<std::uint64_t>::max() / texelSize) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan image readback size overflows");
    }

    const VkImageAspectFlags aspect = descriptor.Format == NGraphics::EImageFormat::D32_FLOAT
                                            ? VK_IMAGE_ASPECT_DEPTH_BIT
                                            : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageSubresourceRange range{
            .aspectMask = aspect,
            .baseMipLevel = subresource.MipLevel,
            .levelCount = 1,
            .baseArrayLayer = subresource.ArrayLayer,
            .layerCount = 1,
    };
    const VkBufferImageCopy copy{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource =
                    {
                            .aspectMask = aspect,
                            .mipLevel = subresource.MipLevel,
                            .baseArrayLayer = subresource.ArrayLayer,
                            .layerCount = 1,
                    },
            .imageOffset = {},
            .imageExtent = {.width = width, .height = height, .depth = 1},
    };
    VkImage image = source.GetImage();
    const std::optional<VulkanImageState> previous = m_allocator.GetResourceStates().GetImageState(image, range);
    if (!previous || previous->Layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Vulkan readback image is uninitialized");
    }
    if (previous->QueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED &&
        previous->QueueFamilyIndex != m_commandPool->QueueFamily) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Vulkan readback image belongs to another queue family");
    }
    return Submit(texels * texelSize,
                  source.GetRetentionToken(),
                  std::move(resourceUse),
                  [image, range, copy](VulkanResourceStateTracker& states, VkCommandBuffer command, VkBuffer staging) {
                      const std::optional<VkImageMemoryBarrier2> barrier = states.TransitionImage({
                              .Image = image,
                              .Usage = EVulkanResourceUsage::TransferRead,
                              .SubresourceRange = range,
                      });
                      if (barrier) {
                          RecordVulkanResourceBarrier(command, *barrier);
                      }
                      vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &copy);
                  });
}

void VulkanReadbackManager::Poll() {
    CheckOwner();
    while (!m_pending.empty()) {
        const PendingReadback& pending = m_pending.front();
        const NGraphics::ECompletionStatus status = NGraphics::NBackend::CompletionAccess::GetStatus(
                pending.Completion,
                m_completionOwner,
                [this](NGraphics::CompletionPoint point) {
                    if (NGraphics::NBackend::CompletionAccess::GetQueue(point) != 1 ||
                        NGraphics::NBackend::CompletionAccess::GetQueueEpoch(point) != m_submissions.GetQueueEpoch()) {
                        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Stale Vulkan readback queue epoch");
                    }
                    return m_submissions.GetCompletionStatus({.Value = point.GetValue()});
                });
        if (status == NGraphics::ECompletionStatus::PENDING) {
            break;
        }

        const std::uint64_t sizeBytes = pending.Work->Staging.GetSizeBytes();
        if (status == NGraphics::ECompletionStatus::FAILED) {
            pending.Result->Fail(NGraphics::EReadbackStatus::DEVICE_LOST);
        } else if (pending.Result->GetStatus() == NGraphics::EReadbackStatus::PENDING) {
            try {
                // VMA rounds invalidation to nonCoherentAtomSize and skips coherent allocations.
                pending.Work->Staging.Invalidate(0, sizeBytes);
                std::vector<std::byte> bytes(static_cast<std::size_t>(sizeBytes));
                std::memcpy(bytes.data(), pending.Work->Mapped, bytes.size());
                pending.Result->Publish(std::move(bytes));
            } catch (...) {
                pending.Result->Fail(NGraphics::EReadbackStatus::FAILED, std::current_exception());
            }
        }
        m_pendingBytes -= sizeBytes;
        m_pending.pop_front();
    }
    try {
        m_submissions.ReleaseCompleted();
    } catch (...) {
        if (!m_submissions.IsDeviceLost()) {
            throw;
        }
    }
}

std::uint64_t VulkanReadbackManager::GetPendingBytes() const {
    CheckOwner();
    return m_pendingBytes;
}

std::uint64_t VulkanReadbackManager::GetMaxBufferBytes() const noexcept {
    return m_maxBufferBytes;
}

} // namespace NVulkan

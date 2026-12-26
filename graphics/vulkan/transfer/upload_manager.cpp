#include "upload_manager.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <string_view>

#include <graphics/vulkan/resource_conversion.h>
#include <graphics/vulkan/transfer/upload_layout.h>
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
    case VK_ERROR_DEVICE_LOST:
        return "VK_ERROR_DEVICE_LOST";
    default:
        return "VK_RESULT_UNKNOWN";
    }
}

void ValidateUploadRange(const VulkanBufferAllocation& destination,
                         std::span<const std::byte> bytes,
                         std::uint64_t destinationOffsetBytes) {
    if (!destination.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan upload destination buffer is invalid");
    }

    if ((destination.GetUsage() & VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Vulkan upload destination buffer requires transfer-destination usage");
    }

    if (bytes.empty()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan buffer upload payload must be non-empty");
    }

    const std::uint64_t sizeBytes = static_cast<std::uint64_t>(bytes.size());
    if (destinationOffsetBytes > destination.GetSizeBytes() ||
        sizeBytes > destination.GetSizeBytes() - destinationOffsetBytes) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan buffer upload range is out of bounds");
    }
}

VkImageSubresourceRange GetSubresourceRange(const NGraphics::ImageUploadRegion& region) {
    return {
            .aspectMask = ToVulkanImageAspect(NGraphics::ImageAspect(region.Aspect)),
            .baseMipLevel = region.MipLevel,
            .levelCount = 1,
            .baseArrayLayer = region.ArrayLayer,
            .layerCount = 1,
    };
}

VulkanImageCopy AdaptLegacyUpload(const VulkanImageUpload& upload) {
    if (upload.Destination == nullptr || !upload.Destination->IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan upload image");
    }
    const NGraphics::ImageDescriptor& descriptor = upload.Destination->GetDescriptor();
    if (descriptor.Format == NGraphics::EImageFormat::D32_FLOAT ||
        descriptor.Format == NGraphics::EImageFormat::BC1_RGBA_UNORM) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED,
                              "Legacy Vulkan upload requires an uncompressed color image");
    }
    if (descriptor.MipLevels != 1 || descriptor.ArrayLayers != 1 ||
        upload.FinalUsage != EVulkanResourceUsage::ShaderSampledRead) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Legacy Vulkan upload requires one sampled mip/layer");
    }
    NGraphics::NBackend::ValidateImageUploadUsage(descriptor, NGraphics::EImageUploadUsage::SAMPLED, false);
    const NGraphics::ImageUploadRegion region{.Width = descriptor.Extent.Width, .Height = descriptor.Extent.Height};
    const NGraphics::NBackend::ImageUploadLayout layout =
            NGraphics::NBackend::ValidateImageUploadLayout(descriptor, region, upload.Bytes.size());
    if (upload.Bytes.size() != layout.RowBytes * layout.RowCount) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Legacy Vulkan upload requires an exact payload size");
    }
    return {.Destination = upload.Destination,
            .Bytes = upload.Bytes,
            .Region = region,
            .Layout = layout,
            .InitialUsage = std::nullopt,
            .FinalUsage = upload.FinalUsage};
}

bool MatchesImageState(const VulkanImageState& actual, EVulkanResourceUsage usage) {
    const VulkanImageState expected = MakeVulkanImageState(usage);
    return actual.Layout == expected.Layout && (actual.StageMask & expected.StageMask) == expected.StageMask &&
           (actual.AccessMask & expected.AccessMask) == expected.AccessMask;
}

bool MatchesInitialUsage(const VulkanImageState& actual, NGraphics::EImageUploadUsage usage) {
    if (MatchesImageState(actual, ToVulkanUploadUsage(usage))) {
        return true;
    }
    switch (usage) {
    case NGraphics::EImageUploadUsage::SAMPLED:
        return MatchesImageState(actual, EVulkanResourceUsage::ShaderSampledRead);
    case NGraphics::EImageUploadUsage::COLOR_ATTACHMENT:
        return MatchesImageState(actual, EVulkanResourceUsage::ColorAttachmentWrite);
    case NGraphics::EImageUploadUsage::DEPTH_ATTACHMENT:
        return MatchesImageState(actual, EVulkanResourceUsage::DepthStencilWrite);
    default:
        return false;
    }
}

bool IsComputeStorage(EVulkanResourceUsage usage) {
    return usage == EVulkanResourceUsage::COMPUTE_STORAGE_READ ||
           usage == EVulkanResourceUsage::COMPUTE_STORAGE_WRITE ||
           usage == EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE;
}

void BeginCommandBuffer(VkCommandBuffer commandBuffer) {
    const VkCommandBufferBeginInfo beginInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            .pInheritanceInfo = nullptr,
    };

    const VkResult result = vkBeginCommandBuffer(commandBuffer, &beginInfo);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to begin Vulkan upload command buffer: {}",
                              GetVkResultName(result));
    }
}

void EndCommandBuffer(VkCommandBuffer commandBuffer) {
    const VkResult result = vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to end Vulkan upload command buffer: {}",
                              GetVkResultName(result));
    }
}

} // namespace

EVulkanResourceUsage ToVulkanUploadUsage(NGraphics::EImageUploadUsage usage) {
    switch (usage) {
    case NGraphics::EImageUploadUsage::UNDEFINED:
        return EVulkanResourceUsage::Undefined;
    case NGraphics::EImageUploadUsage::TRANSFER_SOURCE:
        return EVulkanResourceUsage::TransferRead;
    case NGraphics::EImageUploadUsage::TRANSFER_DESTINATION:
        return EVulkanResourceUsage::TransferWrite;
    case NGraphics::EImageUploadUsage::SAMPLED:
        return EVulkanResourceUsage::GraphicsSampledRead;
    case NGraphics::EImageUploadUsage::COLOR_ATTACHMENT:
        return EVulkanResourceUsage::ColorAttachmentReadWrite;
    case NGraphics::EImageUploadUsage::DEPTH_ATTACHMENT:
        return EVulkanResourceUsage::DepthStencilReadWrite;
    case NGraphics::EImageUploadUsage::COMPUTE_STORAGE_READ:
        return EVulkanResourceUsage::COMPUTE_STORAGE_READ;
    case NGraphics::EImageUploadUsage::COMPUTE_STORAGE_WRITE:
        return EVulkanResourceUsage::COMPUTE_STORAGE_WRITE;
    case NGraphics::EImageUploadUsage::COMPUTE_STORAGE_READ_WRITE:
        return EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE;
    }
    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan image upload usage");
}

VulkanUploadManager::VulkanUploadManager(const VulkanDevice& device,
                                         VulkanMemoryAllocator& memoryAllocator,
                                         VulkanSubmissionManager& submissions,
                                         VulkanResourceStateTracker& resourceStates,
                                         VulkanUploadConfig config)
    : m_device(device)
    , m_memoryAllocator(memoryAllocator)
    , m_submissions(submissions)
    , m_resourceStates(resourceStates)
    , m_config(config)
    , m_handle(device.GetHandle()) {
    if (m_handle == VK_NULL_HANDLE || &device != &memoryAllocator.GetDevice() || &device != &submissions.GetDevice() ||
        &resourceStates != &memoryAllocator.GetResourceStates() || config.ArenaSizeBytes == 0 ||
        config.ArenaSizeBytes > config.MaxStagingBytes || config.MaxBatchUploads == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan upload manager configuration");
    }
    m_queueFamily = m_device.LockGraphicsQueue().GetFamilyIndex();
    m_commandPool = CreateCommandPool();
}

VulkanUploadManager::~VulkanUploadManager() noexcept {
    try {
        for (const auto& arena: m_arenas) {
            if (arena->Completion.Value != 0) {
                m_submissions.Wait(arena->Completion, std::numeric_limits<std::uint64_t>::max());
            }
        }
        m_submissions.ReleaseCompleted();
    } catch (...) {
        // Unknown wait failures cannot justify destroying a command pool or allocation.
        // Confirm device loss or drain the queue before releasing this owner's dependencies.
        try {
            static_cast<void>(m_submissions.Shutdown());
        } catch (...) {
            std::terminate();
        }
    }
    if (m_commandPool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(m_handle, m_commandPool, nullptr);
    }
    m_arenas.clear();
}

VulkanQueueCompletion VulkanUploadManager::UploadBuffer(VulkanBufferAllocation& destination,
                                                        std::span<const std::byte> bytes,
                                                        std::uint64_t destinationOffsetBytes) {
    const VulkanBufferUpload upload{&destination, bytes, destinationOffsetBytes};
    return UploadBatch({&upload, 1});
}

VulkanQueueCompletion VulkanUploadManager::UploadImage(VulkanImageAllocation& destination,
                                                       std::span<const std::byte> bytes,
                                                       EVulkanResourceUsage finalUsage) {
    const VulkanImageUpload upload{&destination, bytes, finalUsage};
    return UploadBatch({}, {&upload, 1});
}

VulkanQueueCompletion VulkanUploadManager::UploadBatch(std::span<const VulkanBufferUpload> buffers,
                                                       std::span<const VulkanImageUpload> images) {
    if (buffers.size() > m_config.MaxBatchUploads || images.size() > m_config.MaxBatchUploads - buffers.size() ||
        (buffers.empty() && images.empty())) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan upload batch count");
    }
    CheckOwner();
    std::vector<VulkanImageCopy> copies;
    copies.reserve(images.size());
    for (const VulkanImageUpload& image: images) {
        copies.push_back(AdaptLegacyUpload(image));
    }
    return SubmitBatch(buffers, copies);
}

VulkanQueueCompletion VulkanUploadManager::UploadSubresources(std::span<const VulkanImageCopy> copies) {
    CheckOwner();
    if (copies.empty() || copies.size() > m_config.MaxBatchUploads) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid Vulkan image upload batch count");
    }
    return SubmitBatch({}, copies);
}

void VulkanUploadManager::CheckOwner() const {
    if (std::this_thread::get_id() != m_ownerThread) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Vulkan upload requires its graphics owner thread");
    }
}

void VulkanUploadManager::ValidateImageState(const VulkanImageCopy& copy) const {
    if (copy.Destination == nullptr || !copy.Destination->BelongsTo(m_memoryAllocator) ||
        (copy.Destination->GetUsage() & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid or foreign Vulkan upload destination image");
    }
    if (!copy.IsFirstInSubresource) {
        return;
    }
    if (!m_device.GetGraphicsCapabilities().QueueTopology.Compute &&
        (IsComputeStorage(copy.FinalUsage) ||
         (copy.InitialUsage && IsComputeStorage(ToVulkanUploadUsage(*copy.InitialUsage))))) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Vulkan upload requires compute on its graphics queue");
    }
    const std::optional<VulkanImageState> previous =
            m_resourceStates.GetImageState(copy.Destination->GetImage(), GetSubresourceRange(copy.Region));
    if (previous && previous->QueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED &&
        previous->QueueFamilyIndex != m_queueFamily) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan upload image belongs to another queue family");
    }
    if (!copy.InitialUsage) {
        return;
    }
    if (!MatchesInitialUsage(previous.value_or(VulkanImageState{}), *copy.InitialUsage)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Vulkan upload initial usage disagrees with tracked state");
    }
}

VulkanQueueCompletion VulkanUploadManager::SubmitBatch(std::span<const VulkanBufferUpload> buffers,
                                                       std::span<const VulkanImageCopy> images) {
    // Plan all aligned staging slices before touching the arena or resource state.
    // The layout uses packed block rows, so source padding never becomes part of a GPU copy.
    std::uint64_t sizeBytes = 0;
    std::uint64_t payloadBytes = 0;
    std::vector<std::uint64_t> offsets;
    offsets.reserve(buffers.size() + images.size());
    for (const VulkanBufferUpload& upload: buffers) {
        if (upload.Destination == nullptr) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Null Vulkan upload buffer");
        }
        if (!upload.Destination->BelongsTo(m_memoryAllocator)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Foreign Vulkan upload destination buffer");
        }
        ValidateUploadRange(*upload.Destination, upload.Bytes, upload.DestinationOffsetBytes);
        offsets.push_back(NInternal::AppendUploadSlice(sizeBytes, upload.Bytes.size()));
        payloadBytes += upload.Bytes.size();
    }
    for (const VulkanImageCopy& upload: images) {
        ValidateImageState(upload);
        const std::size_t packedBytes = upload.Layout.RowBytes * upload.Layout.RowCount;
        offsets.push_back(NInternal::AppendUploadSlice(sizeBytes,
                                                       packedBytes,
                                                       std::max<std::size_t>(4, upload.Layout.BlockBytes)));
        payloadBytes += packedBytes;
    }
    // Each arena owns one command buffer and one in-flight batch. Only exact timeline
    // completion makes a previously submitted arena eligible for reset and host writes.
    ReleaseCompleted();
    StagingArena& arena = AcquireArena(sizeBytes);
    arena.Destinations.clear();
    arena.Destinations.reserve(offsets.size());
    const VkResult resetResult = vkResetCommandBuffer(arena.CommandBuffer, 0);
    if (resetResult != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to reset Vulkan upload command buffer: {}",
                              GetVkResultName(resetResult));
    }
    try {
        BeginCommandBuffer(arena.CommandBuffer);
        // Recording owns provisional state transitions. If recording or submission throws,
        // the transaction restores the tracker and the catch releases temporary destination owners.
        VulkanResourceStateTracker::Transaction stateTransaction = m_resourceStates.BeginTransaction();
        std::size_t index = 0;
        for (const VulkanBufferUpload& upload: buffers) {
            const std::uint64_t offset = offsets[index++];
            std::memcpy(arena.Mapped + offset, upload.Bytes.data(), upload.Bytes.size());
            arena.Destinations.push_back(upload.Destination->GetRetentionToken());
            for (const VkBufferMemoryBarrier2& barrier: m_resourceStates.TransitionBufferRanges({
                         .Buffer = upload.Destination->GetBuffer(),
                         .Offset = upload.DestinationOffsetBytes,
                         .Size = upload.Bytes.size(),
                         .Usage = EVulkanResourceUsage::TransferWrite,
                 })) {
                RecordVulkanResourceBarrier(arena.CommandBuffer, barrier);
            }
            const VkBufferCopy copyRegion{
                    .srcOffset = offset,
                    .dstOffset = upload.DestinationOffsetBytes,
                    .size = upload.Bytes.size(),
            };
            vkCmdCopyBuffer(arena.CommandBuffer,
                            arena.Staging.GetBuffer(),
                            upload.Destination->GetBuffer(),
                            1,
                            &copyRegion);
        }
        for (const VulkanImageCopy& upload: images) {
            const std::uint64_t offset = offsets[index++];
            const NGraphics::ImageUploadRegion& region = upload.Region;
            const NGraphics::NBackend::ImageUploadLayout& layout = upload.Layout;
            const std::byte* source = upload.Bytes.data() + region.SourceOffsetBytes;
            if (layout.RowBytes == layout.RowPitchBytes) {
                std::memcpy(arena.Mapped + offset, source, layout.RowBytes * layout.RowCount);
            } else {
                for (std::size_t row = 0; row < layout.RowCount; ++row) {
                    std::memcpy(arena.Mapped + offset + row * layout.RowBytes,
                                source + row * layout.RowPitchBytes,
                                layout.RowBytes);
                }
            }

            VkImage image = upload.Destination->GetImage();
            const VkImageSubresourceRange range = GetSubresourceRange(region);
            // Disjoint boxes sharing this aspect/mip/layer use the same transfer state.
            // Retain the native destination on the first box and finalize its state on the last.
            if (upload.IsFirstInSubresource) {
                arena.Destinations.push_back(upload.Destination->GetRetentionToken());
                if (const auto barrier = m_resourceStates.TransitionImage({
                            .Image = image,
                            .Usage = EVulkanResourceUsage::TransferWrite,
                            .SubresourceRange = range,
                    })) {
                    RecordVulkanResourceBarrier(arena.CommandBuffer, *barrier);
                }
            }
            const VkBufferImageCopy copyRegion{
                    .bufferOffset = offset,
                    .bufferRowLength = 0,
                    .bufferImageHeight = 0,
                    .imageSubresource = {.aspectMask = range.aspectMask,
                                         .mipLevel = region.MipLevel,
                                         .baseArrayLayer = region.ArrayLayer,
                                         .layerCount = 1},
                    .imageOffset = {.x = static_cast<std::int32_t>(region.OffsetX),
                                    .y = static_cast<std::int32_t>(region.OffsetY),
                                    .z = 0},
                    .imageExtent = {.width = region.Width, .height = region.Height, .depth = 1},
            };
            vkCmdCopyBufferToImage(arena.CommandBuffer,
                                   arena.Staging.GetBuffer(),
                                   image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   1,
                                   &copyRegion);
            if (upload.IsLastInSubresource) {
                if (const auto barrier = m_resourceStates.TransitionImage({
                            .Image = image,
                            .Usage = upload.FinalUsage,
                            .SubresourceRange = range,
                    })) {
                    RecordVulkanResourceBarrier(arena.CommandBuffer, *barrier);
                }
            }
        }
        // VMA rounds non-coherent flushes to nonCoherentAtomSize and skips coherent memory.
        arena.Staging.Flush(0, sizeBytes);
        EndCommandBuffer(arena.CommandBuffer);
        const VkCommandBufferSubmitInfo commandBufferInfo{
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .pNext = nullptr,
                .commandBuffer = arena.CommandBuffer,
                .deviceMask = 0,
        };
        const VulkanQueueCompletion completion = m_submissions.SubmitGraphics({.WaitSemaphores = {},
                                                                               .CommandBuffers = {commandBufferInfo},
                                                                               .SignalSemaphores = {},
                                                                               .Fence = VK_NULL_HANDLE,
                                                                               .ResourceUses = arena.Destinations});
        // Successful submission transfers a copy of the destination owners to submission
        // retirement. Publish the matching completion on the arena and commit tracked state
        // without allocation or failure. The arena keeps staging alive until ReleaseCompleted.
        arena.Completion = completion;
        arena.PayloadBytes = payloadBytes;
        arena.UploadCount = offsets.size();
        stateTransaction.Commit();
        m_statistics.SubmittedBytes += payloadBytes;
        m_statistics.SubmittedUploads += offsets.size();
        ++m_statistics.Submissions;
        m_statistics.PendingHighWaterBytes = std::max(m_statistics.PendingHighWaterBytes, GetStatistics().PendingBytes);
        return completion;
    } catch (...) {
        arena.Destinations.clear();
        throw;
    }
}

VulkanUploadManager::StagingArena& VulkanUploadManager::AcquireArena(std::uint64_t sizeBytes) {
    if (sizeBytes > m_config.MaxStagingBytes) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan upload batch exceeds staging budget");
    }
    for (const auto& arena: m_arenas) {
        if (arena->Completion.Value == 0 && arena->Staging.GetSizeBytes() >= sizeBytes) {
            return *arena;
        }
    }
    const std::uint64_t capacity = std::max(m_config.ArenaSizeBytes, sizeBytes);
    // Evict only idle arenas when a larger batch needs the bounded staging budget.
    for (auto arena = m_arenas.begin();
         capacity > m_config.MaxStagingBytes - m_statistics.StagingBytes && arena != m_arenas.end();) {
        if ((*arena)->Completion.Value == 0) {
            m_statistics.StagingBytes -= (*arena)->Staging.GetSizeBytes();
            vkFreeCommandBuffers(m_handle, m_commandPool, 1, &(*arena)->CommandBuffer);
            arena = m_arenas.erase(arena);
        } else {
            ++arena;
        }
    }
    if (capacity > m_config.MaxStagingBytes - m_statistics.StagingBytes) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_READY, "Vulkan staging budget exhausted; retry after completion");
    }
    m_arenas.reserve(m_arenas.size() + 1);
    auto arena = std::make_unique<StagingArena>();
    arena->Staging = CreateVulkanStagingBuffer(m_memoryAllocator, capacity);
    arena->Mapped = static_cast<std::byte*>(arena->Staging.Map());
    arena->CommandBuffer = AllocateCommandBuffer();
    m_arenas.push_back(std::move(arena));
    m_statistics.StagingBytes += capacity;
    m_statistics.StagingHighWaterBytes = std::max(m_statistics.StagingHighWaterBytes, m_statistics.StagingBytes);
    ++m_statistics.ArenaAllocations;
    return *m_arenas.back();
}

void VulkanUploadManager::ReleaseCompleted() {
    CheckOwner();
    m_submissions.ReleaseCompleted();
    for (const auto& arena: m_arenas) {
        if (arena->Completion.Value != 0 && m_submissions.IsCompleted(arena->Completion)) {
            arena->Completion = {};
            arena->PayloadBytes = 0;
            arena->UploadCount = 0;
            arena->Destinations.clear();
        }
    }
}

std::size_t VulkanUploadManager::GetPendingUploadCount() const noexcept {
    return GetStatistics().PendingUploads;
}

VulkanUploadStatistics VulkanUploadManager::GetStatistics() const noexcept {
    VulkanUploadStatistics statistics = m_statistics;
    for (const auto& arena: m_arenas) {
        if (arena->Completion.Value != 0) {
            statistics.PendingBytes += arena->PayloadBytes;
            statistics.PendingUploads += arena->UploadCount;
            ++statistics.PendingBatches;
        }
    }
    return statistics;
}

VkCommandPool VulkanUploadManager::CreateCommandPool() const {
    const VkCommandPoolCreateInfo createInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = m_queueFamily,
    };

    VkCommandPool commandPool = VK_NULL_HANDLE;
    const VkResult result = vkCreateCommandPool(m_handle, &createInfo, nullptr, &commandPool);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to create Vulkan upload command pool: {}",
                              GetVkResultName(result));
    }

    return commandPool;
}

VkCommandBuffer VulkanUploadManager::AllocateCommandBuffer() const {
    const VkCommandBufferAllocateInfo allocateInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .pNext = nullptr,
            .commandPool = m_commandPool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
    };

    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    const VkResult result = vkAllocateCommandBuffers(m_handle, &allocateInfo, &commandBuffer);
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Failed to allocate Vulkan upload command buffer: {}",
                              GetVkResultName(result));
    }

    return commandBuffer;
}

} // namespace NVulkan

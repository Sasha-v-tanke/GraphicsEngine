#include "../resource_state.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <limits>
#include <utility>

#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NVulkan {

namespace {

bool HasWriteAccess(VkAccessFlags2 accessMask) noexcept;

VkImageMemoryBarrier2 MakeImageBarrier(VkImage image,
                                       VulkanImageState source,
                                       VulkanImageState destination,
                                       VkImageSubresourceRange subresourceRange) {
    return {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .pNext = nullptr,
            .srcStageMask =
                    source.StageMask | ((!HasWriteAccess(source.AccessMask) && !HasWriteAccess(destination.AccessMask))
                                                ? source.LastWriteStageMask
                                                : 0),
            .srcAccessMask =
                    source.AccessMask | ((!HasWriteAccess(source.AccessMask) && !HasWriteAccess(destination.AccessMask))
                                                 ? source.LastWriteAccessMask
                                                 : 0),
            .dstStageMask = destination.StageMask,
            .dstAccessMask = destination.AccessMask,
            .oldLayout = source.Layout,
            .newLayout = destination.Layout,
            .srcQueueFamilyIndex = source.QueueFamilyIndex,
            .dstQueueFamilyIndex = destination.QueueFamilyIndex,
            .image = image,
            .subresourceRange = subresourceRange,
    };
}

VkBufferMemoryBarrier2 MakeBufferBarrier(VkBuffer buffer,
                                         VkDeviceSize offset,
                                         VkDeviceSize size,
                                         VulkanBufferState source,
                                         VulkanBufferState destination) {
    return {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .pNext = nullptr,
            .srcStageMask =
                    source.StageMask | ((!HasWriteAccess(source.AccessMask) && !HasWriteAccess(destination.AccessMask))
                                                ? source.LastWriteStageMask
                                                : 0),
            .srcAccessMask =
                    source.AccessMask | ((!HasWriteAccess(source.AccessMask) && !HasWriteAccess(destination.AccessMask))
                                                 ? source.LastWriteAccessMask
                                                 : 0),
            .dstStageMask = destination.StageMask,
            .dstAccessMask = destination.AccessMask,
            .srcQueueFamilyIndex = source.QueueFamilyIndex,
            .dstQueueFamilyIndex = destination.QueueFamilyIndex,
            .buffer = buffer,
            .offset = offset,
            .size = size,
    };
}

bool HasWriteAccess(VkAccessFlags2 accessMask) noexcept {
    constexpr VkAccessFlags2 WRITE_ACCESS_MASK = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                                 VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                                 VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                                 VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

    return (accessMask & WRITE_ACCESS_MASK) != 0;
}

template<class TState>
TState AdvanceWriteProvenance(TState source, TState destination) noexcept {
    if (HasWriteAccess(destination.AccessMask)) {
        destination.LastWriteStageMask = destination.StageMask;
        destination.LastWriteAccessMask = destination.AccessMask;
    } else {
        destination.LastWriteStageMask = source.LastWriteStageMask;
        destination.LastWriteAccessMask = source.LastWriteAccessMask;
        if (HasWriteAccess(source.AccessMask)) {
            destination.LastWriteStageMask |= source.StageMask;
            destination.LastWriteAccessMask |= source.AccessMask;
        }
    }
    return destination;
}

bool RequiresBarrier(VulkanImageState source, VulkanImageState destination) noexcept {
    return HasWriteAccess(source.AccessMask) || HasWriteAccess(destination.AccessMask) ||
           source.LastWriteAccessMask != 0 || source.Layout != destination.Layout ||
           source.QueueFamilyIndex != destination.QueueFamilyIndex;
}

bool RequiresBarrier(VulkanBufferState source, VulkanBufferState destination) noexcept {
    return HasWriteAccess(source.AccessMask) || HasWriteAccess(destination.AccessMask) ||
           source.LastWriteAccessMask != 0 || source.QueueFamilyIndex != destination.QueueFamilyIndex;
}

VulkanBufferState MergeReadStates(VulkanBufferState source, VulkanBufferState destination) noexcept {
    return {
            .StageMask = source.StageMask | destination.StageMask,
            .AccessMask = source.AccessMask | destination.AccessMask,
            .QueueFamilyIndex = destination.QueueFamilyIndex,
            .LastWriteStageMask = source.LastWriteStageMask,
            .LastWriteAccessMask = source.LastWriteAccessMask,
    };
}

VulkanImageState MergeReadStates(VulkanImageState source, VulkanImageState destination) noexcept {
    return {
            .StageMask = source.StageMask | destination.StageMask,
            .AccessMask = source.AccessMask | destination.AccessMask,
            .Layout = destination.Layout,
            .QueueFamilyIndex = destination.QueueFamilyIndex,
            .LastWriteStageMask = source.LastWriteStageMask,
            .LastWriteAccessMask = source.LastWriteAccessMask,
    };
}

template<class TState>
void ValidateInitialQueueFamily(TState state) {
    if (state.QueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Vulkan resource with explicit queue family requires imported initial state");
    }
}

template<class TState>
TState ResolveQueueFamily(TState source, TState destination) {
    if (source.QueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED) {
        if (destination.QueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "Vulkan ownership transfer requires an imported source queue family");
        }
        return destination;
    }

    if (destination.QueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED) {
        destination.QueueFamilyIndex = source.QueueFamilyIndex;
    }
    return destination;
}

void ValidateTransitionUsage(EVulkanResourceUsage usage) {
    if (usage == EVulkanResourceUsage::Undefined) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Vulkan resource transition requires a defined destination usage");
    }
}

VkDeviceSize RangeEnd(VkDeviceSize offset, VkDeviceSize size) noexcept {
    if (size == VK_WHOLE_SIZE) {
        return std::numeric_limits<VkDeviceSize>::max();
    }
    return offset + size;
}

bool RangesOverlap(VkDeviceSize leftOffset,
                   VkDeviceSize leftSize,
                   VkDeviceSize rightOffset,
                   VkDeviceSize rightSize) noexcept {
    return leftOffset < RangeEnd(rightOffset, rightSize) && rightOffset < RangeEnd(leftOffset, leftSize);
}

bool StateEquals(VulkanBufferState left, VulkanBufferState right) noexcept {
    return left.StageMask == right.StageMask && left.AccessMask == right.AccessMask &&
           left.QueueFamilyIndex == right.QueueFamilyIndex && left.LastWriteStageMask == right.LastWriteStageMask &&
           left.LastWriteAccessMask == right.LastWriteAccessMask;
}

bool HasBufferRangeOverlap(const std::vector<VulkanResourceStateTracker::BufferRangeState>& ranges,
                           VkBuffer buffer,
                           VkDeviceSize offset,
                           VkDeviceSize size) noexcept {
    return std::ranges::any_of(ranges, [&](const auto& range) {
        return range.Buffer == buffer && RangesOverlap(range.Offset, range.Size, offset, size);
    });
}

std::optional<VulkanBufferState>
FindBufferRangeSource(const std::vector<VulkanResourceStateTracker::BufferRangeState>& ranges,
                      VkBuffer buffer,
                      VkDeviceSize offset,
                      VkDeviceSize size,
                      bool throwOnMixedState) {
    std::optional<VulkanBufferState> source;
    VkDeviceSize coveredOffset = offset;
    const VkDeviceSize requestedEnd = RangeEnd(offset, size);

    while (coveredOffset < requestedEnd) {
        bool found = false;
        for (const VulkanResourceStateTracker::BufferRangeState& range: ranges) {
            if (range.Buffer != buffer || range.Offset > coveredOffset ||
                coveredOffset >= RangeEnd(range.Offset, range.Size)) {
                continue;
            }

            if (!source.has_value()) {
                source = range.State;
            } else if (!StateEquals(*source, range.State)) {
                if (!throwOnMixedState) {
                    return std::nullopt;
                }
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                      "Vulkan buffer transition range has mixed tracked states");
            }

            coveredOffset = std::min(RangeEnd(range.Offset, range.Size), requestedEnd);
            found = true;
            break;
        }

        if (!found) {
            return std::nullopt;
        }
    }

    return source;
}

void ReplaceBufferRange(std::vector<VulkanResourceStateTracker::BufferRangeState>& ranges,
                        VkBuffer buffer,
                        VkDeviceSize offset,
                        VkDeviceSize size,
                        VulkanBufferState state) {
    const VkDeviceSize replacementEnd = RangeEnd(offset, size);
    std::vector<VulkanResourceStateTracker::BufferRangeState> replacement;
    replacement.reserve(ranges.size() + 2);

    for (const VulkanResourceStateTracker::BufferRangeState& range: ranges) {
        if (range.Buffer != buffer || !RangesOverlap(range.Offset, range.Size, offset, size)) {
            replacement.push_back(range);
            continue;
        }

        if (range.Offset < offset) {
            replacement.push_back({
                    .Buffer = range.Buffer,
                    .Offset = range.Offset,
                    .Size = offset - range.Offset,
                    .State = range.State,
            });
        }

        const VkDeviceSize rangeEnd = RangeEnd(range.Offset, range.Size);
        if (replacementEnd < rangeEnd) {
            replacement.push_back({
                    .Buffer = range.Buffer,
                    .Offset = replacementEnd,
                    .Size = rangeEnd == std::numeric_limits<VkDeviceSize>::max() ? VK_WHOLE_SIZE
                                                                                 : rangeEnd - replacementEnd,
                    .State = range.State,
            });
        }
    }

    replacement.push_back({
            .Buffer = buffer,
            .Offset = offset,
            .Size = size,
            .State = state,
    });
    ranges = std::move(replacement);
}

} // namespace

VulkanImageState MakeVulkanImageState(EVulkanResourceUsage usage, std::uint32_t queueFamilyIndex) {
    switch (usage) {
    case EVulkanResourceUsage::Undefined:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_NONE,
                .AccessMask = 0,
                .Layout = VK_IMAGE_LAYOUT_UNDEFINED,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::Present:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_NONE,
                .AccessMask = 0,
                .Layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::ColorAttachmentReadWrite:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .AccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .Layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::ColorAttachmentWrite:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .AccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .Layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::TransferRead:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .AccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                .Layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::TransferWrite:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .AccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .Layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::DepthStencilWrite:
    case EVulkanResourceUsage::DepthStencilReadWrite:
        return {.StageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                .AccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                              (usage == EVulkanResourceUsage::DepthStencilReadWrite
                                       ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                       : 0),
                .Layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                .QueueFamilyIndex = queueFamilyIndex};
    case EVulkanResourceUsage::GRAPHICS_STORAGE_READ:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                .AccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                .Layout = VK_IMAGE_LAYOUT_GENERAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::COMPUTE_STORAGE_READ:
    case EVulkanResourceUsage::COMPUTE_STORAGE_WRITE:
    case EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .AccessMask =
                        (usage == EVulkanResourceUsage::COMPUTE_STORAGE_WRITE ? 0
                                                                              : VK_ACCESS_2_SHADER_STORAGE_READ_BIT) |
                        (usage == EVulkanResourceUsage::COMPUTE_STORAGE_READ ? 0
                                                                             : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
                .Layout = VK_IMAGE_LAYOUT_GENERAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::VertexRead:
    case EVulkanResourceUsage::IndexRead:
    case EVulkanResourceUsage::UniformRead:
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer-only image state");
    case EVulkanResourceUsage::GraphicsSampledRead:
    case EVulkanResourceUsage::ShaderSampledRead:
        return {
                .StageMask = usage == EVulkanResourceUsage::GraphicsSampledRead
                                   ? VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT
                                   : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                .AccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                .Layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    }

    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Unknown Vulkan image usage");
}

VulkanBufferState MakeVulkanBufferState(EVulkanResourceUsage usage, std::uint32_t queueFamilyIndex) {
    switch (usage) {
    case EVulkanResourceUsage::Undefined:
    case EVulkanResourceUsage::Present:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_NONE,
                .AccessMask = 0,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::ColorAttachmentReadWrite:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .AccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::ColorAttachmentWrite:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .AccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::TransferRead:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .AccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::TransferWrite:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .AccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::DepthStencilWrite:
    case EVulkanResourceUsage::DepthStencilReadWrite:
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image-only buffer state");
    case EVulkanResourceUsage::VertexRead:
        return {VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT,
                VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
                queueFamilyIndex};
    case EVulkanResourceUsage::IndexRead:
        return {VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT, queueFamilyIndex};
    case EVulkanResourceUsage::UniformRead:
        return {VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_ACCESS_2_UNIFORM_READ_BIT, queueFamilyIndex};
    case EVulkanResourceUsage::GRAPHICS_STORAGE_READ:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                .AccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::COMPUTE_STORAGE_READ:
    case EVulkanResourceUsage::COMPUTE_STORAGE_WRITE:
    case EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE:
        return {
                .StageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .AccessMask =
                        (usage == EVulkanResourceUsage::COMPUTE_STORAGE_WRITE ? 0
                                                                              : VK_ACCESS_2_SHADER_STORAGE_READ_BIT) |
                        (usage == EVulkanResourceUsage::COMPUTE_STORAGE_READ ? 0
                                                                             : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
                .QueueFamilyIndex = queueFamilyIndex,
        };
    case EVulkanResourceUsage::GraphicsSampledRead:
    case EVulkanResourceUsage::ShaderSampledRead:
        return {
                .StageMask = usage == EVulkanResourceUsage::GraphicsSampledRead
                                   ? VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT
                                   : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                .AccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                .QueueFamilyIndex = queueFamilyIndex,
        };
    }

    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Unknown Vulkan buffer usage");
}

VulkanResourceStateTracker::Transaction VulkanResourceStateTracker::BeginTransaction() {
    return Transaction{*this};
}

void RecordVulkanResourceBarrier(VkCommandBuffer commandBuffer, const VkImageMemoryBarrier2& barrier) {
    const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .pNext = nullptr,
            .dependencyFlags = 0,
            .memoryBarrierCount = 0,
            .pMemoryBarriers = nullptr,
            .bufferMemoryBarrierCount = 0,
            .pBufferMemoryBarriers = nullptr,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &barrier,
    };
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

void RecordVulkanResourceBarrier(VkCommandBuffer commandBuffer, const VkBufferMemoryBarrier2& barrier) {
    const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .pNext = nullptr,
            .dependencyFlags = 0,
            .memoryBarrierCount = 0,
            .pMemoryBarriers = nullptr,
            .bufferMemoryBarrierCount = 1,
            .pBufferMemoryBarriers = &barrier,
            .imageMemoryBarrierCount = 0,
            .pImageMemoryBarriers = nullptr,
    };
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

void VulkanResourceStateTracker::ImportImage(VkImage image,
                                             VkImageSubresourceRange subresourceRange,
                                             VulkanImageState state) {
    if (image == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan image state import requires an image");
    }

    state = AdvanceWriteProvenance(state, state);
    for (const ImageKey key: MakeImageKeys(image, subresourceRange)) {
        m_images[key] = state;
    }
}

VulkanResourceStateTracker::Transaction::Transaction(VulkanResourceStateTracker& tracker)
    : m_tracker(&tracker)
    , m_images(tracker.m_images)
    , m_buffers(tracker.m_buffers) {
}

VulkanResourceStateTracker::Transaction::Transaction(Transaction&& other) noexcept
    : m_tracker(std::exchange(other.m_tracker, nullptr))
    , m_images(std::move(other.m_images))
    , m_buffers(std::move(other.m_buffers)) {
}

VulkanResourceStateTracker::Transaction&
VulkanResourceStateTracker::Transaction::operator=(Transaction&& other) noexcept {
    if (this != &other) {
        Rollback();
        m_tracker = std::exchange(other.m_tracker, nullptr);
        m_images = std::move(other.m_images);
        m_buffers = std::move(other.m_buffers);
    }
    return *this;
}

VulkanResourceStateTracker::Transaction::~Transaction() {
    Rollback();
}

void VulkanResourceStateTracker::Transaction::Commit() noexcept {
    m_tracker = nullptr;
}

void VulkanResourceStateTracker::Transaction::Rollback() noexcept {
    if (m_tracker != nullptr) {
        m_tracker->m_images.swap(m_images);
        m_tracker->m_buffers.swap(m_buffers);
        m_tracker = nullptr;
    }
}

void VulkanResourceStateTracker::ForgetImage(VkImage image) noexcept {
    for (auto it = m_images.begin(); it != m_images.end();) {
        if (it->first.Image == image) {
            it = m_images.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<VulkanImageState>
VulkanResourceStateTracker::GetImageState(VkImage image, VkImageSubresourceRange subresourceRange) const {
    std::optional<VulkanImageState> state;
    for (const ImageKey key: MakeImageKeys(image, subresourceRange)) {
        const auto it = m_images.find(key);
        if (it == m_images.end()) {
            return std::nullopt;
        }

        if (!state.has_value()) {
            state = it->second;
            continue;
        }

        if (state->StageMask != it->second.StageMask || state->AccessMask != it->second.AccessMask ||
            state->Layout != it->second.Layout || state->QueueFamilyIndex != it->second.QueueFamilyIndex ||
            state->LastWriteStageMask != it->second.LastWriteStageMask ||
            state->LastWriteAccessMask != it->second.LastWriteAccessMask) {
            return std::nullopt;
        }
    }

    return state;
}

std::optional<VkImageMemoryBarrier2>
VulkanResourceStateTracker::TransitionImage(const VulkanImageTransition& transition) {
    if (transition.Image == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan image transition requires an image");
    }
    ValidateTransitionUsage(transition.Usage);

    const std::vector<ImageKey> keys = MakeImageKeys(transition.Image, transition.SubresourceRange);
    VulkanImageState destination = MakeVulkanImageState(transition.Usage, transition.QueueFamilyIndex);
    std::optional<VulkanImageState> source;
    bool hasUntrackedSubresource = false;
    for (const ImageKey key: keys) {
        const auto it = m_images.find(key);
        if (it == m_images.end()) {
            hasUntrackedSubresource = true;
            continue;
        }

        if (!source.has_value()) {
            source = it->second;
            continue;
        }

        if (source->StageMask != it->second.StageMask || source->AccessMask != it->second.AccessMask ||
            source->Layout != it->second.Layout || source->QueueFamilyIndex != it->second.QueueFamilyIndex ||
            source->LastWriteStageMask != it->second.LastWriteStageMask ||
            source->LastWriteAccessMask != it->second.LastWriteAccessMask) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "Vulkan image transition range has mixed tracked states");
        }
    }

    if (hasUntrackedSubresource && source.has_value()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Vulkan image transition range is only partially tracked");
    }

    if (!source.has_value()) {
        ValidateInitialQueueFamily(destination);
        destination = AdvanceWriteProvenance(VulkanImageState{}, destination);
        for (const ImageKey key: keys) {
            m_images.emplace(key, destination);
        }
        return MakeImageBarrier(transition.Image,
                                MakeVulkanImageState(EVulkanResourceUsage::Undefined),
                                destination,
                                transition.SubresourceRange);
    }

    destination = ResolveQueueFamily(*source, destination);

    if (!RequiresBarrier(*source, destination)) {
        for (const ImageKey key: keys) {
            m_images[key] = MergeReadStates(*source, destination);
        }
        return std::nullopt;
    }

    const VulkanImageState trackedDestination = AdvanceWriteProvenance(*source, destination);
    for (const ImageKey key: keys) {
        m_images[key] = trackedDestination;
    }

    return MakeImageBarrier(transition.Image, *source, destination, transition.SubresourceRange);
}

void VulkanResourceStateTracker::ImportBuffer(VkBuffer buffer,
                                              VkDeviceSize offset,
                                              VkDeviceSize size,
                                              VulkanBufferState state) {
    if (buffer == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan buffer state import requires a buffer");
    }

    ReplaceBufferRange(m_buffers, buffer, offset, size, AdvanceWriteProvenance(state, state));
}

void VulkanResourceStateTracker::ForgetBuffer(VkBuffer buffer) noexcept {
    for (auto it = m_buffers.begin(); it != m_buffers.end();) {
        if (it->Buffer == buffer) {
            it = m_buffers.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<VulkanBufferState>
VulkanResourceStateTracker::GetBufferState(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size) const {
    return FindBufferRangeSource(m_buffers, buffer, offset, size, false);
}

std::optional<VkBufferMemoryBarrier2>
VulkanResourceStateTracker::TransitionBuffer(const VulkanBufferTransition& transition) {
    if (transition.Buffer == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan buffer transition requires a buffer");
    }
    ValidateTransitionUsage(transition.Usage);

    VulkanBufferState destination = MakeVulkanBufferState(transition.Usage, transition.QueueFamilyIndex);
    const std::optional<VulkanBufferState> source =
            FindBufferRangeSource(m_buffers, transition.Buffer, transition.Offset, transition.Size, true);
    if (!source.has_value()) {
        if (HasBufferRangeOverlap(m_buffers, transition.Buffer, transition.Offset, transition.Size)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "Vulkan buffer transition range is only partially tracked");
        }

        ValidateInitialQueueFamily(destination);
        destination = AdvanceWriteProvenance(VulkanBufferState{}, destination);
        m_buffers.push_back({
                .Buffer = transition.Buffer,
                .Offset = transition.Offset,
                .Size = transition.Size,
                .State = destination,
        });
        return std::nullopt;
    }

    destination = ResolveQueueFamily(*source, destination);

    if (!RequiresBarrier(*source, destination)) {
        ReplaceBufferRange(m_buffers,
                           transition.Buffer,
                           transition.Offset,
                           transition.Size,
                           MergeReadStates(*source, destination));
        return std::nullopt;
    }

    ReplaceBufferRange(m_buffers,
                       transition.Buffer,
                       transition.Offset,
                       transition.Size,
                       AdvanceWriteProvenance(*source, destination));
    return MakeBufferBarrier(transition.Buffer, transition.Offset, transition.Size, *source, destination);
}

void VulkanResourceStateTracker::ValidateBufferReadback(VkBuffer buffer,
                                                        VkDeviceSize offset,
                                                        VkDeviceSize size,
                                                        std::uint32_t queueFamily) const {
    const VkDeviceSize end = RangeEnd(offset, size);
    while (offset < end) {
        const auto source = std::ranges::find_if(m_buffers, [buffer, offset](const BufferRangeState& range) {
            return range.Buffer == buffer && range.Offset <= offset && offset < RangeEnd(range.Offset, range.Size);
        });
        if (source == m_buffers.end() || source->State.StageMask == VK_PIPELINE_STAGE_2_NONE) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Vulkan readback buffer range is uninitialized");
        }
        if (source->State.QueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED &&
            source->State.QueueFamilyIndex != queueFamily) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "Vulkan readback buffer belongs to another queue family");
        }
        offset = RangeEnd(source->Offset, source->Size);
    }
}

std::vector<VkBufferMemoryBarrier2>
VulkanResourceStateTracker::TransitionBufferRanges(const VulkanBufferTransition& transition) {
    if (transition.Buffer == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan buffer transition requires a buffer");
    }
    ValidateTransitionUsage(transition.Usage);

    const VkDeviceSize transitionEnd = RangeEnd(transition.Offset, transition.Size);
    VkDeviceSize coveredOffset = transition.Offset;
    std::vector<BufferRangeState> sources;

    while (coveredOffset < transitionEnd) {
        const BufferRangeState* source = nullptr;
        for (const BufferRangeState& range: m_buffers) {
            if (range.Buffer == transition.Buffer && range.Offset <= coveredOffset &&
                coveredOffset < RangeEnd(range.Offset, range.Size)) {
                source = &range;
                break;
            }
        }

        if (source == nullptr) {
            if (sources.empty() &&
                !HasBufferRangeOverlap(m_buffers, transition.Buffer, transition.Offset, transition.Size)) {
                VulkanBufferState destination = MakeVulkanBufferState(transition.Usage, transition.QueueFamilyIndex);
                ValidateInitialQueueFamily(destination);
                destination = AdvanceWriteProvenance(VulkanBufferState{}, destination);
                m_buffers.push_back({
                        .Buffer = transition.Buffer,
                        .Offset = transition.Offset,
                        .Size = transition.Size,
                        .State = destination,
                });
                return {};
            }

            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "Vulkan buffer transition range is only partially tracked");
        }

        const VkDeviceSize sourceEnd = RangeEnd(source->Offset, source->Size);
        const VkDeviceSize segmentEnd = std::min(sourceEnd, transitionEnd);
        sources.push_back({
                .Buffer = transition.Buffer,
                .Offset = coveredOffset,
                .Size = segmentEnd == std::numeric_limits<VkDeviceSize>::max() ? VK_WHOLE_SIZE
                                                                               : segmentEnd - coveredOffset,
                .State = source->State,
        });
        coveredOffset = segmentEnd;
    }

    std::vector<BufferRangeState> replacement = m_buffers;
    std::vector<VkBufferMemoryBarrier2> barriers;
    barriers.reserve(sources.size());
    for (const BufferRangeState& source: sources) {
        VulkanBufferState destination = MakeVulkanBufferState(transition.Usage, transition.QueueFamilyIndex);
        destination = ResolveQueueFamily(source.State, destination);
        if (RequiresBarrier(source.State, destination)) {
            barriers.push_back(
                    MakeBufferBarrier(transition.Buffer, source.Offset, source.Size, source.State, destination));
        } else {
            destination = MergeReadStates(source.State, destination);
        }
        ReplaceBufferRange(replacement,
                           transition.Buffer,
                           source.Offset,
                           source.Size,
                           AdvanceWriteProvenance(source.State, destination));
    }

    m_buffers.swap(replacement);
    return barriers;
}

std::size_t VulkanResourceStateTracker::ImageKeyHash::operator()(ImageKey key) const noexcept {
    std::size_t hash = std::hash<VkImage>{}(key.Image);
    hash ^= std::hash<VkImageAspectFlags>{}(key.AspectMask) + 0x9E3779B9U + (hash << 6U) + (hash >> 2U);
    hash ^= std::hash<std::uint32_t>{}(key.MipLevel) + 0x9E3779B9U + (hash << 6U) + (hash >> 2U);
    hash ^= std::hash<std::uint32_t>{}(key.ArrayLayer) + 0x9E3779B9U + (hash << 6U) + (hash >> 2U);
    return hash;
}

VulkanResourceStateTracker::ImageKey
VulkanResourceStateTracker::MakeImageKey(VkImage image, VkImageSubresourceRange subresourceRange) {
    return {
            .Image = image,
            .AspectMask = subresourceRange.aspectMask,
            .MipLevel = subresourceRange.baseMipLevel,
            .ArrayLayer = subresourceRange.baseArrayLayer,
    };
}

std::vector<VulkanResourceStateTracker::ImageKey>
VulkanResourceStateTracker::MakeImageKeys(VkImage image, VkImageSubresourceRange subresourceRange) {
    if (subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS ||
        subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS || subresourceRange.levelCount == 0 ||
        subresourceRange.layerCount == 0 || subresourceRange.aspectMask == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Vulkan image state tracking requires explicit non-empty subresource ranges");
    }

    std::vector<ImageKey> keys;
    VkImageAspectFlags remainingAspects = subresourceRange.aspectMask;
    while (remainingAspects != 0) {
        const VkImageAspectFlags aspect = remainingAspects & (0U - remainingAspects);
        remainingAspects &= ~aspect;

        for (std::uint32_t mip = 0; mip < subresourceRange.levelCount; ++mip) {
            for (std::uint32_t layer = 0; layer < subresourceRange.layerCount; ++layer) {
                keys.push_back({
                        .Image = image,
                        .AspectMask = aspect,
                        .MipLevel = subresourceRange.baseMipLevel + mip,
                        .ArrayLayer = subresourceRange.baseArrayLayer + layer,
                });
            }
        }
    }
    return keys;
}

} // namespace NVulkan

#include "compute_scope.h"

#include <algorithm>
#include <limits>

#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NVulkan {

VulkanComputeScope::VulkanComputeScope(VkCommandBuffer commands,
                                       const NGraphics::GraphicsShaderComputeCapabilities& capabilities,
                                       VulkanResourceStateTracker& states)
    : m_commands(commands)
    , m_capabilities(capabilities)
    , m_states(states)
    , m_transaction(states.BeginTransaction()) {
    if (commands == VK_NULL_HANDLE || !capabilities.Compute || capabilities.MaxComputeWorkGroupCountX == 0 ||
        capabilities.MaxComputeWorkGroupCountY == 0 || capabilities.MaxComputeWorkGroupCountZ == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute recording is unavailable");
    }
}

void VulkanComputeScope::EnsureOpen() const {
    if (!m_open || m_failed) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Compute scope is closed or failed");
    }
}

void VulkanComputeScope::CheckStorageUsage(EVulkanResourceUsage usage) {
    if (usage != EVulkanResourceUsage::COMPUTE_STORAGE_READ && usage != EVulkanResourceUsage::COMPUTE_STORAGE_WRITE &&
        usage != EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute scope requires storage usage");
    }
}

bool VulkanComputeScope::SameRange(VkImageSubresourceRange left, VkImageSubresourceRange right) noexcept {
    return left.aspectMask == right.aspectMask && left.baseMipLevel == right.baseMipLevel &&
           left.levelCount == right.levelCount && left.baseArrayLayer == right.baseArrayLayer &&
           left.layerCount == right.layerCount;
}

bool VulkanComputeScope::SupportsAccess(EVulkanResourceUsage allowed, EVulkanResourceUsage requested) noexcept {
    return allowed == requested || allowed == EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE;
}

void VulkanComputeScope::BindPipeline(VkPipeline pipeline,
                                      VkPipelineLayout layout,
                                      std::span<const VkDescriptorSetLayout> requiredSetLayouts) {
    EnsureOpen();
    if (pipeline == VK_NULL_HANDLE || layout == VK_NULL_HANDLE ||
        std::ranges::any_of(requiredSetLayouts, [](VkDescriptorSetLayout set) { return set == VK_NULL_HANDLE; })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute pipeline binding");
    }
    try {
        std::vector<VkDescriptorSetLayout> layouts(requiredSetLayouts.begin(), requiredSetLayouts.end());
        std::vector<BoundSet> boundSets(layouts.size());
        vkCmdBindPipeline(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        m_layout = layout;
        m_requiredSetLayouts.swap(layouts);
        m_boundSets.swap(boundSets);
        m_bufferUses.clear();
        m_imageUses.clear();
    } catch (...) {
        m_failed = true;
        throw;
    }
}

void VulkanComputeScope::BindDescriptorSet(std::uint32_t setIndex, const VulkanComputeDescriptorSetBinding& binding) {
    EnsureOpen();
    if (m_layout == VK_NULL_HANDLE || setIndex >= m_requiredSetLayouts.size() || binding.Set == VK_NULL_HANDLE ||
        binding.Layout != m_requiredSetLayouts[setIndex]) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor set or layout");
    }
    for (const auto& buffer: binding.Buffers) {
        CheckStorageUsage(buffer.Access);
        if (buffer.Buffer == VK_NULL_HANDLE || buffer.Size == 0 ||
            (buffer.Size != VK_WHOLE_SIZE && buffer.Offset > std::numeric_limits<VkDeviceSize>::max() - buffer.Size)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor buffer");
        }
    }
    for (const auto& image: binding.Images) {
        CheckStorageUsage(image.Access);
        if (image.Image == VK_NULL_HANDLE || image.Range.aspectMask == 0 || image.Range.levelCount == 0 ||
            image.Range.layerCount == 0 || image.Range.levelCount == VK_REMAINING_MIP_LEVELS ||
            image.Range.layerCount == VK_REMAINING_ARRAY_LAYERS) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor image");
        }
    }
    try {
        BoundSet snapshot;
        snapshot.IsBound = true;
        snapshot.Set = binding.Set;
        snapshot.Buffers.assign(binding.Buffers.begin(), binding.Buffers.end());
        snapshot.Images.assign(binding.Images.begin(), binding.Images.end());
        vkCmdBindDescriptorSets(m_commands,
                                VK_PIPELINE_BIND_POINT_COMPUTE,
                                m_layout,
                                setIndex,
                                1,
                                &binding.Set,
                                0,
                                nullptr);
        m_boundSets[setIndex] = std::move(snapshot);
        m_bufferUses.clear();
        m_imageUses.clear();
    } catch (...) {
        m_failed = true;
        throw;
    }
}

bool VulkanComputeScope::HasBoundBuffer(VkBuffer buffer,
                                        VkDeviceSize offset,
                                        VkDeviceSize size,
                                        EVulkanResourceUsage usage) const {
    for (const auto& set: m_boundSets) {
        if (!set.IsBound) {
            continue;
        }
        for (const auto& resource: set.Buffers) {
            if (resource.Buffer == buffer && resource.Offset == offset && resource.Size == size &&
                SupportsAccess(resource.Access, usage)) {
                return true;
            }
        }
    }
    return false;
}

bool VulkanComputeScope::HasBoundImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage) const {
    for (const auto& set: m_boundSets) {
        if (!set.IsBound) {
            continue;
        }
        for (const auto& resource: set.Images) {
            if (resource.Image == image && SameRange(resource.Range, range) && SupportsAccess(resource.Access, usage)) {
                return true;
            }
        }
    }
    return false;
}

void VulkanComputeScope::UseBuffer(VkBuffer buffer,
                                   VkDeviceSize offset,
                                   VkDeviceSize size,
                                   EVulkanResourceUsage usage) {
    EnsureOpen();
    CheckStorageUsage(usage);
    if (buffer == VK_NULL_HANDLE || size == 0 ||
        (size != VK_WHOLE_SIZE && offset > std::numeric_limits<VkDeviceSize>::max() - size) ||
        !HasBoundBuffer(buffer, offset, size, usage)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute storage buffer is not bound");
    }
    const auto it = std::ranges::find_if(m_bufferUses, [&](const auto& use) {
        return use.Buffer == buffer && use.Offset == offset && use.Size == size;
    });
    if (it != m_bufferUses.end()) {
        it->Usage = usage;
        return;
    }
    if (std::ranges::any_of(m_bufferUses, [&](const auto& use) {
            const VkDeviceSize leftEnd =
                    use.Size == VK_WHOLE_SIZE ? std::numeric_limits<VkDeviceSize>::max() : use.Offset + use.Size;
            const VkDeviceSize rightEnd =
                    size == VK_WHOLE_SIZE ? std::numeric_limits<VkDeviceSize>::max() : offset + size;
            return use.Buffer == buffer && use.Offset < rightEnd && offset < leftEnd;
        })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Overlapping compute buffer declarations");
    }
    try {
        m_bufferUses.push_back({buffer, offset, size, usage});
    } catch (...) {
        m_failed = true;
        throw;
    }
}

void VulkanComputeScope::UseImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage) {
    EnsureOpen();
    CheckStorageUsage(usage);
    if (image == VK_NULL_HANDLE || range.aspectMask == 0 || range.levelCount == 0 || range.layerCount == 0 ||
        range.levelCount == VK_REMAINING_MIP_LEVELS || range.layerCount == VK_REMAINING_ARRAY_LAYERS ||
        !HasBoundImage(image, range, usage)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute storage image is not bound");
    }
    const auto it = std::ranges::find_if(m_imageUses, [&](const auto& use) {
        return use.Image == image && SameRange(use.SubresourceRange, range);
    });
    if (it != m_imageUses.end()) {
        it->Usage = usage;
        return;
    }
    try {
        m_imageUses.push_back({image, usage, range});
    } catch (...) {
        m_failed = true;
        throw;
    }
}

void VulkanComputeScope::ApplyResourceTransitions() {
    for (const auto& use: m_bufferUses) {
        for (const auto& barrier: m_states.TransitionBufferRanges(use)) {
            RecordVulkanResourceBarrier(m_commands, barrier);
        }
    }
    for (const auto& use: m_imageUses) {
        if (const auto barrier = m_states.TransitionImage(use); barrier.has_value()) {
            RecordVulkanResourceBarrier(m_commands, *barrier);
        }
    }
}

void VulkanComputeScope::Dispatch(std::uint32_t groupsX, std::uint32_t groupsY, std::uint32_t groupsZ) {
    EnsureOpen();
    if (m_layout == VK_NULL_HANDLE || groupsX == 0 || groupsY == 0 || groupsZ == 0 ||
        groupsX > m_capabilities.MaxComputeWorkGroupCountX || groupsY > m_capabilities.MaxComputeWorkGroupCountY ||
        groupsZ > m_capabilities.MaxComputeWorkGroupCountZ) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute dispatch groups");
    }
    if (std::ranges::any_of(m_boundSets, [](const BoundSet& set) { return !set.IsBound; })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Required compute descriptor set is not bound");
    }
    try {
        ApplyResourceTransitions();
        vkCmdDispatch(m_commands, groupsX, groupsY, groupsZ);
    } catch (...) {
        m_failed = true;
        throw;
    }
}

void VulkanComputeScope::End() {
    EnsureOpen();
    m_transaction.Commit();
    m_open = false;
}

} // namespace NVulkan

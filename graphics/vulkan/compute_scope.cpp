#include "compute_scope.h"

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
    if (!m_open) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Compute scope is closed");
    }
}

void VulkanComputeScope::CheckStorageUsage(EVulkanResourceUsage usage) {
    if (usage != EVulkanResourceUsage::ComputeStorageRead && usage != EVulkanResourceUsage::ComputeStorageWrite &&
        usage != EVulkanResourceUsage::ComputeStorageReadWrite) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute scope requires storage usage");
    }
}

void VulkanComputeScope::BindPipeline(VkPipeline pipeline, VkPipelineLayout layout) {
    EnsureOpen();
    if (pipeline == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute pipeline and layout are required");
    }
    vkCmdBindPipeline(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    m_layout = layout;
}

void VulkanComputeScope::BindDescriptorSet(std::uint32_t setIndex, VkDescriptorSet set) {
    EnsureOpen();
    if (m_layout == VK_NULL_HANDLE || set == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor binding");
    }
    vkCmdBindDescriptorSets(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, setIndex, 1, &set, 0, nullptr);
}

void VulkanComputeScope::UseBuffer(VkBuffer buffer,
                                   VkDeviceSize offset,
                                   VkDeviceSize size,
                                   EVulkanResourceUsage usage) {
    EnsureOpen();
    CheckStorageUsage(usage);
    if (buffer == VK_NULL_HANDLE || size == 0 ||
        (size != VK_WHOLE_SIZE && offset > std::numeric_limits<VkDeviceSize>::max() - size)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute storage buffer range");
    }
    for (const auto& barrier: m_states.TransitionBufferRanges({buffer, offset, size, usage})) {
        RecordVulkanResourceBarrier(m_commands, barrier);
    }
}

void VulkanComputeScope::UseImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage) {
    EnsureOpen();
    CheckStorageUsage(usage);
    if (image == VK_NULL_HANDLE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute storage image is required");
    }
    if (const auto barrier = m_states.TransitionImage({image, usage, range}); barrier.has_value()) {
        RecordVulkanResourceBarrier(m_commands, *barrier);
    }
}

void VulkanComputeScope::Dispatch(std::uint32_t groupsX, std::uint32_t groupsY, std::uint32_t groupsZ) {
    EnsureOpen();
    if (m_layout == VK_NULL_HANDLE || groupsX == 0 || groupsY == 0 || groupsZ == 0 ||
        groupsX > m_capabilities.MaxComputeWorkGroupCountX || groupsY > m_capabilities.MaxComputeWorkGroupCountY ||
        groupsZ > m_capabilities.MaxComputeWorkGroupCountZ) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute dispatch groups");
    }
    vkCmdDispatch(m_commands, groupsX, groupsY, groupsZ);
}

void VulkanComputeScope::End() {
    EnsureOpen();
    m_transaction.Commit();
    m_open = false;
}

} // namespace NVulkan

#pragma once

#include <cstdint>
#include <vulkan.h>

#include <graphics/graphics_capabilities.h>
#include <graphics/vulkan/resource_state.h>
#include <lib/common/wrapper/non_transferable.h>

namespace NVulkan {

// Backend-private recording scope. A real, backend-owned compute VkPipeline and descriptor set are borrowed,
// never created by this scope. The caller owns the command buffer, GPU object lifetimes, and submission retirement.
// A failed scope rolls back tracked states; the caller must discard its partially recorded command buffer.
class VulkanComputeScope final: public NCommon::NonTransferable {
public:
    VulkanComputeScope(VkCommandBuffer commands,
                       const NGraphics::GraphicsShaderComputeCapabilities& capabilities,
                       VulkanResourceStateTracker& states);

    void BindPipeline(VkPipeline pipeline, VkPipelineLayout layout);
    void BindDescriptorSet(std::uint32_t setIndex, VkDescriptorSet set);
    void UseBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, EVulkanResourceUsage usage);
    void UseImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage);
    void Dispatch(std::uint32_t groupsX, std::uint32_t groupsY, std::uint32_t groupsZ);
    void End();

private:
    void EnsureOpen() const;
    static void CheckStorageUsage(EVulkanResourceUsage usage);

    VkCommandBuffer m_commands = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    NGraphics::GraphicsShaderComputeCapabilities m_capabilities;
    VulkanResourceStateTracker& m_states;
    VulkanResourceStateTracker::Transaction m_transaction;
    bool m_open = true;
};

} // namespace NVulkan

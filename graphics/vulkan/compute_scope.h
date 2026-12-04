#pragma once

#include <cstdint>
#include <span>
#include <vector>
#include <vulkan.h>

#include <graphics/graphics_capabilities.h>
#include <graphics/vulkan/resource_state.h>
#include <lib/common/wrapper/non_transferable.h>

namespace NVulkan {

struct VulkanComputeBufferBinding {
    std::uint32_t Binding = 0;
    VkBuffer Buffer = VK_NULL_HANDLE;
    VkDeviceSize Offset = 0;
    VkDeviceSize Size = VK_WHOLE_SIZE;
    EVulkanResourceUsage Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
};

struct VulkanComputeImageBinding {
    std::uint32_t Binding = 0;
    VkImage Image = VK_NULL_HANDLE;
    VkImageSubresourceRange Range{};
    EVulkanResourceUsage Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
};

// Snapshot of backend-owned vkUpdateDescriptorSets writes and shader access metadata. The caller must ensure
// that Set/Layout and the listed resources correspond to the actual VkDescriptorSet and pipeline layout.
struct VulkanComputeDescriptorSetBinding {
    VkDescriptorSet Set = VK_NULL_HANDLE;
    VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
    std::span<const VulkanComputeBufferBinding> Buffers;
    std::span<const VulkanComputeImageBinding> Images;
};

// Backend-private recording scope. A real, backend-owned compute VkPipeline and descriptor set are borrowed,
// never created by this scope. The caller owns the command buffer, GPU object lifetimes, and submission retirement.
// A fatal recording failure rolls back tracked states; the caller must discard its partially recorded command buffer.
class VulkanComputeScope final: public NCommon::NonTransferable {
public:
    VulkanComputeScope(VkCommandBuffer commands,
                       const NGraphics::GraphicsShaderComputeCapabilities& capabilities,
                       VulkanResourceStateTracker& states);

    void BindPipeline(VkPipeline pipeline,
                      VkPipelineLayout layout,
                      std::span<const VkDescriptorSetLayout> requiredSetLayouts = {});
    void BindDescriptorSet(std::uint32_t setIndex, const VulkanComputeDescriptorSetBinding& binding);
    void UseBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, EVulkanResourceUsage usage);
    void UseImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage);
    void Dispatch(std::uint32_t groupsX, std::uint32_t groupsY, std::uint32_t groupsZ);
    void End();

private:
    struct BoundSet {
        bool IsBound = false;
        VkDescriptorSet Set = VK_NULL_HANDLE;
        std::vector<VulkanComputeBufferBinding> Buffers;
        std::vector<VulkanComputeImageBinding> Images;
    };

    void EnsureOpen() const;
    static void CheckStorageUsage(EVulkanResourceUsage usage);
    static bool SameRange(VkImageSubresourceRange left, VkImageSubresourceRange right) noexcept;
    static bool SupportsAccess(EVulkanResourceUsage allowed, EVulkanResourceUsage requested) noexcept;
    bool HasBoundBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, EVulkanResourceUsage usage) const;
    bool HasBoundImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage) const;
    void ApplyResourceTransitions();

private:
    VkCommandBuffer m_commands = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    NGraphics::GraphicsShaderComputeCapabilities m_capabilities;
    VulkanResourceStateTracker& m_states;
    VulkanResourceStateTracker::Transaction m_transaction;
    std::vector<VkDescriptorSetLayout> m_requiredSetLayouts;
    std::vector<BoundSet> m_boundSets;
    std::vector<VulkanBufferTransition> m_bufferUses;
    std::vector<VulkanImageTransition> m_imageUses;
    bool m_open = true;
    bool m_failed = false;
};

} // namespace NVulkan

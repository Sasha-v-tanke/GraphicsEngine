#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <vector>
#include <vulkan.h>

#include <graphics/graphics_capabilities.h>
#include <graphics/vulkan/resource_state.h>
#include <lib/common/wrapper/non_transferable.h>

namespace NVulkan {

struct VulkanComputeDomain {
    VkDevice Device = VK_NULL_HANDLE;
    std::uint64_t Epoch = 0;
    std::uint32_t QueueFamily = VK_QUEUE_FAMILY_IGNORED;

    friend bool operator==(const VulkanComputeDomain&, const VulkanComputeDomain&) = default;
};

// Issued by the backend creator of this immutable native representation. The owner pins the exact generation.
struct VulkanComputeLease {
    VulkanComputeDomain Domain;
    std::shared_ptr<const std::atomic_uint64_t> LiveGeneration;
    std::uint64_t Generation = 0;
    std::shared_ptr<const void> Owner;
};

struct VulkanComputeBindingSlot {
    std::uint32_t Binding = 0;
    bool Image = false;
};

struct VulkanComputeSetLayout {
    VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
    std::span<const VulkanComputeBindingSlot> StorageSlots;
};

struct VulkanResolvedComputePipeline {
    VkPipeline Pipeline = VK_NULL_HANDLE;
    VkPipelineLayout Layout = VK_NULL_HANDLE;
    std::span<const VulkanComputeSetLayout> RequiredSets;
    VulkanComputeLease Lease;
};

// Owner-lane invocation around an already begun command buffer, outside rendering.
// Recorded states are isolated until the frame/queue owner reports accepted native submit.
class VulkanComputeRecording final: public NCommon::NonTransferable {
public:
    VulkanComputeRecording(VkCommandBuffer commands,
                           VulkanComputeDomain domain,
                           const NGraphics::GraphicsShaderComputeCapabilities& capabilities,
                           VulkanResourceStateTracker& states);
    ~VulkanComputeRecording();

    [[nodiscard]] VulkanResourceStateTracker& States();
    [[nodiscard]] VkCommandBuffer Commands() const noexcept {
        return m_commands;
    }
    [[nodiscard]] const std::vector<std::shared_ptr<const void>>& ResourceUses() const;

private:
    friend class VulkanComputeScope;
    friend class VulkanRenderingScope;
    friend class VulkanFrameContextRing;

    void PublishAccepted() noexcept;
    void EnterScope();
    void ExitScope(bool failed) noexcept;
    void ValidateLease(const VulkanComputeLease& lease) const;
    void Retain(const VulkanComputeLease& lease);
    void EnsureIdle() const;
    void EnsureOwner() const;

private:
    VulkanResourceStateTracker& m_published;
    VulkanResourceStateTracker m_local;
    VkCommandBuffer m_commands;
    VulkanComputeDomain m_domain;
    const std::thread::id m_ownerLane = std::this_thread::get_id();
    NGraphics::GraphicsShaderComputeCapabilities m_capabilities;
    std::vector<std::shared_ptr<const void>> m_owners;
    bool m_active = false;
    bool m_failed = false;
    bool m_publishedOnce = false;
};

struct VulkanComputeBufferBinding {
    std::uint32_t Binding = 0;
    VkBuffer Buffer = VK_NULL_HANDLE;
    VkDeviceSize Offset = 0;
    VkDeviceSize Size = VK_WHOLE_SIZE;
    EVulkanResourceUsage Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
    VulkanComputeLease Lease;
};

struct VulkanComputeImageBinding {
    std::uint32_t Binding = 0;
    VkImage Image = VK_NULL_HANDLE;
    VkImageSubresourceRange Range{};
    EVulkanResourceUsage Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
    VulkanComputeLease Lease;
};

// Snapshot of backend-owned vkUpdateDescriptorSets writes and shader access metadata. The caller must ensure
// that Set/Layout and the listed resources correspond to the actual VkDescriptorSet and pipeline layout.
struct VulkanComputeDescriptorSetBinding {
    VkDescriptorSet Set = VK_NULL_HANDLE;
    VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
    std::span<const VulkanComputeBufferBinding> Buffers;
    std::span<const VulkanComputeImageBinding> Images;
    VulkanComputeLease Lease;
};

// Backend-private recording scope. A real, backend-owned compute VkPipeline and descriptor set are borrowed,
// never created by this scope. The caller owns the command buffer, GPU object lifetimes, and submission retirement.
// A fatal recording failure rolls back tracked states; the caller must discard its partially recorded command buffer.
class VulkanComputeScope final: public NCommon::NonTransferable {
public:
    explicit VulkanComputeScope(VulkanComputeRecording& recording);
    ~VulkanComputeScope();

    void BindPipeline(const VulkanResolvedComputePipeline& pipeline);
    void BindDescriptorSet(std::uint32_t setIndex, const VulkanComputeDescriptorSetBinding& binding);
    void UseBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, EVulkanResourceUsage usage);
    void UseImage(VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage usage);
    void Dispatch(std::uint32_t groupsX, std::uint32_t groupsY, std::uint32_t groupsZ);
    void End();

private:
    struct BoundSet {
        VkDescriptorSetLayout RequiredLayout = VK_NULL_HANDLE;
        std::vector<VulkanComputeBindingSlot> RequiredSlots;
        bool IsBound = false;
        VulkanComputeLease Lease;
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
    void ValidateDispatchBindings() const;

private:
    VkCommandBuffer m_commands = VK_NULL_HANDLE;
    VulkanComputeRecording& m_recording;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VulkanComputeLease m_pipelineLease;
    NGraphics::GraphicsShaderComputeCapabilities m_capabilities;
    VulkanResourceStateTracker& m_states;
    VulkanResourceStateTracker::Transaction m_transaction;
    std::vector<BoundSet> m_boundSets;
    std::vector<VulkanBufferTransition> m_bufferUses;
    std::vector<VulkanImageTransition> m_imageUses;
    bool m_open = true;
    bool m_failed = false;
};

} // namespace NVulkan

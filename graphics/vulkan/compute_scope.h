#pragma once

#include <atomic>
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
    EVulkanResourceUsage Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
};

struct VulkanComputeSetLayout {
    VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
    std::vector<VulkanComputeBindingSlot> StorageSlots;
};

// Owner-lane invocation around an already begun command buffer, outside rendering.
// Recorded states are isolated until the frame/queue owner reports accepted native submit.
class VulkanComputeRecording final: public NCommon::NonTransferable {
public:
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
    friend struct VulkanComputeRecordingTestAccess;

    VulkanComputeRecording(VkCommandBuffer commands,
                           VulkanComputeDomain domain,
                           const NGraphics::GraphicsShaderComputeCapabilities& capabilities,
                           VulkanResourceStateTracker& states,
                           bool allowRendering = true);

    void PublishAccepted() noexcept;
    void EnterScope();
    void ExitScope(bool failed) noexcept;
    void ValidateLease(const VulkanComputeLease& lease) const;
    void Retain(const VulkanComputeLease& lease);
    void EnsureIdle() const;
    void EnsureOwner() const;
    [[nodiscard]] VkCommandBuffer CommandsForRendering() const;

private:
    VulkanResourceStateTracker& m_published;
    VulkanResourceStateTracker m_local;
    VkCommandBuffer m_commands;
    VulkanComputeDomain m_domain;
    const bool m_allowRendering;
    const std::thread::id m_ownerLane = std::this_thread::get_id();
    NGraphics::GraphicsShaderComputeCapabilities m_capabilities;
    std::vector<std::shared_ptr<const void>> m_owners;
    bool m_active = false;
    bool m_failed = false;
    bool m_publishedOnce = false;
};

class VulkanComputeRepresentationOwner;

class VulkanResolvedComputePipeline {
    friend class VulkanComputeRepresentationOwner;
    friend class VulkanComputeScope;

    VkPipeline m_pipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    std::vector<VulkanComputeSetLayout> m_requiredSets;
    VulkanComputeLease m_lease;
};

class VulkanComputeBufferBinding {
    friend class VulkanComputeRepresentationOwner;
    friend class VulkanComputeScope;

    std::uint32_t m_binding = 0;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VkDeviceSize m_offset = 0;
    VkDeviceSize m_size = VK_WHOLE_SIZE;
    EVulkanResourceUsage m_access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
    VulkanComputeLease m_lease;
};

class VulkanComputeImageBinding {
    friend class VulkanComputeRepresentationOwner;
    friend class VulkanComputeScope;

    std::uint32_t m_binding = 0;
    VkImage m_image = VK_NULL_HANDLE;
    VkImageSubresourceRange m_range{};
    EVulkanResourceUsage m_access = EVulkanResourceUsage::COMPUTE_STORAGE_READ;
    VulkanComputeLease m_lease;
};

class VulkanComputeDescriptorSetBinding {
    friend class VulkanComputeRepresentationOwner;
    friend class VulkanComputeScope;

    VkDescriptorSet m_set = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_layout = VK_NULL_HANDLE;
    std::vector<VulkanComputeBufferBinding> m_buffers;
    std::vector<VulkanComputeImageBinding> m_images;
    VulkanComputeLease m_lease;
};

// Narrow backend-only trust boundary: only a native representation owner may issue snapshots, and
// cannot supply another object's owner or generation. A derived owner issues handles it actually owns
// and records the real descriptor writes and kernel metadata, never arbitrary client inputs.
class VulkanComputeRepresentationOwner: public std::enable_shared_from_this<VulkanComputeRepresentationOwner>,
                                        public NCommon::NonTransferable {
public:
    virtual ~VulkanComputeRepresentationOwner() = default;

protected:
    explicit VulkanComputeRepresentationOwner(VulkanComputeDomain domain);

    void Invalidate() noexcept;
    // Binding layouts and descriptor contents are explicit: pass an empty span where none are used.
    [[nodiscard]] VulkanResolvedComputePipeline
    IssuePipeline(VkPipeline pipeline, VkPipelineLayout layout, std::span<const VulkanComputeSetLayout> sets) const;
    [[nodiscard]] VulkanComputeBufferBinding IssueBuffer(std::uint32_t slot,
                                                         VkBuffer buffer,
                                                         VkDeviceSize offset,
                                                         VkDeviceSize size,
                                                         EVulkanResourceUsage access) const;
    [[nodiscard]] VulkanComputeImageBinding
    IssueImage(std::uint32_t slot, VkImage image, VkImageSubresourceRange range, EVulkanResourceUsage access) const;
    [[nodiscard]] VulkanComputeDescriptorSetBinding IssueSet(VkDescriptorSet set,
                                                             VkDescriptorSetLayout layout,
                                                             std::span<const VulkanComputeBufferBinding> buffers,
                                                             std::span<const VulkanComputeImageBinding> images) const;

private:
    [[nodiscard]] VulkanComputeLease IssueLease() const;

private:
    const VulkanComputeDomain m_domain;
    std::shared_ptr<std::atomic_uint64_t> m_generation;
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

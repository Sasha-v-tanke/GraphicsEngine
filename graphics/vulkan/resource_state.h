#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>
#include <vulkan.h>

#include <GraphicsEngine/lib/common/wrapper/non_copyable.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NVulkan {

class VulkanComputeRecording;

enum class EVulkanResourceUsage {
    Undefined,
    Present,
    ColorAttachmentWrite,
    ColorAttachmentReadWrite,
    TransferRead,
    TransferWrite,
    ShaderSampledRead,
    GraphicsSampledRead,
    DepthStencilWrite,
    DepthStencilReadWrite,
    VertexRead,
    IndexRead,
    UniformRead,
    COMPUTE_STORAGE_READ,
    COMPUTE_STORAGE_WRITE,
    COMPUTE_STORAGE_READ_WRITE,
    GRAPHICS_STORAGE_READ,
};

struct VulkanImageState {
    VkPipelineStageFlags2 StageMask = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 AccessMask = 0;
    VkImageLayout Layout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::uint32_t QueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    VkPipelineStageFlags2 LastWriteStageMask = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 LastWriteAccessMask = 0;
};

struct VulkanImageTransition {
    VkImage Image = VK_NULL_HANDLE;
    EVulkanResourceUsage Usage = EVulkanResourceUsage::Undefined;
    VkImageSubresourceRange SubresourceRange{};
    std::uint32_t QueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
};

[[nodiscard]] VulkanImageState MakeVulkanImageState(EVulkanResourceUsage usage,
                                                    std::uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED);

struct VulkanBufferState {
    VkPipelineStageFlags2 StageMask = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 AccessMask = 0;
    std::uint32_t QueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    VkPipelineStageFlags2 LastWriteStageMask = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 LastWriteAccessMask = 0;
};

struct VulkanBufferTransition {
    VkBuffer Buffer = VK_NULL_HANDLE;
    VkDeviceSize Offset = 0;
    VkDeviceSize Size = VK_WHOLE_SIZE;
    EVulkanResourceUsage Usage = EVulkanResourceUsage::Undefined;
    std::uint32_t QueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
};

[[nodiscard]] VulkanBufferState MakeVulkanBufferState(EVulkanResourceUsage usage,
                                                      std::uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED);

void RecordVulkanResourceBarrier(VkCommandBuffer commandBuffer, const VkImageMemoryBarrier2& barrier);

void RecordVulkanResourceBarrier(VkCommandBuffer commandBuffer, const VkBufferMemoryBarrier2& barrier);

class VulkanResourceStateTracker final: public NCommon::NonTransferable {
public:
    class Transaction;

    [[nodiscard]] Transaction BeginTransaction();

    // Replace from an authoritative snapshot; preserve explicit LastWrite* provenance on read-only imports.
    void ImportImage(VkImage image, VkImageSubresourceRange subresourceRange, VulkanImageState state);

    void ForgetImage(VkImage image) noexcept;

    [[nodiscard]] std::optional<VulkanImageState> GetImageState(VkImage image,
                                                                VkImageSubresourceRange subresourceRange) const;

    [[nodiscard]] std::optional<VkImageMemoryBarrier2> TransitionImage(const VulkanImageTransition& transition);

    // Same snapshot replacement contract as ImportImage.
    void ImportBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VulkanBufferState state);

    void ForgetBuffer(VkBuffer buffer) noexcept;

    [[nodiscard]] std::optional<VulkanBufferState>
    GetBufferState(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size) const;

    [[nodiscard]] std::optional<VkBufferMemoryBarrier2> TransitionBuffer(const VulkanBufferTransition& transition);

    [[nodiscard]] std::vector<VkBufferMemoryBarrier2> TransitionBufferRanges(const VulkanBufferTransition& transition);

    struct BufferRangeState {
        VkBuffer Buffer = VK_NULL_HANDLE;
        VkDeviceSize Offset = 0;
        VkDeviceSize Size = VK_WHOLE_SIZE;
        VulkanBufferState State;
    };

private:
    struct ImageKey {
        VkImage Image = VK_NULL_HANDLE;
        VkImageAspectFlags AspectMask = 0;
        std::uint32_t MipLevel = 0;
        std::uint32_t ArrayLayer = 0;

        [[nodiscard]] friend bool operator==(ImageKey left, ImageKey right) noexcept = default;
    };

    struct ImageKeyHash {
        [[nodiscard]] std::size_t operator()(ImageKey key) const noexcept;
    };

    [[nodiscard]] static ImageKey MakeImageKey(VkImage image, VkImageSubresourceRange subresourceRange);
    [[nodiscard]] static std::vector<ImageKey> MakeImageKeys(VkImage image, VkImageSubresourceRange subresourceRange);

private:
    friend class VulkanComputeRecording;
    friend class VulkanReadbackManager;

    void
    ValidateBufferReadback(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, std::uint32_t queueFamily) const;

private:
    std::atomic_flag m_recording = {};
    std::unordered_map<ImageKey, VulkanImageState, ImageKeyHash> m_images;
    std::vector<BufferRangeState> m_buffers;
};

class VulkanResourceStateTracker::Transaction final: public NCommon::NonCopyable {
public:
    explicit Transaction(VulkanResourceStateTracker& tracker);
    Transaction(Transaction&& other) noexcept;
    Transaction& operator=(Transaction&& other) noexcept;
    ~Transaction();

    void Commit() noexcept;

private:
    void Rollback() noexcept;

private:
    VulkanResourceStateTracker* m_tracker = nullptr;
    std::unordered_map<ImageKey, VulkanImageState, ImageKeyHash> m_images;
    std::vector<BufferRangeState> m_buffers;
};

} // namespace NVulkan

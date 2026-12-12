#include "compute_scope.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NVulkan {

VulkanComputeRepresentationOwner::VulkanComputeRepresentationOwner(VulkanComputeDomain domain)
    : m_domain(domain)
    , m_generation(std::make_shared<std::atomic_uint64_t>(1)) {
}

void VulkanComputeRepresentationOwner::Invalidate() noexcept {
    if (m_generation->fetch_add(1) == std::numeric_limits<std::uint64_t>::max()) {
        std::terminate(); // A wrapped generation could make a stale lease appear valid.
    }
}

VulkanComputeLease VulkanComputeRepresentationOwner::IssueLease() const {
    return {m_domain, m_generation, m_generation->load(), shared_from_this()};
}

VulkanResolvedComputePipeline
VulkanComputeRepresentationOwner::IssuePipeline(VkPipeline pipeline,
                                                VkPipelineLayout layout,
                                                std::span<const VulkanComputeSetLayout> sets) const {
    VulkanResolvedComputePipeline result;
    result.m_pipeline = pipeline;
    result.m_layout = layout;
    result.m_requiredSets.assign(sets.begin(), sets.end());
    result.m_lease = IssueLease();
    return result;
}

VulkanComputeBufferBinding VulkanComputeRepresentationOwner::IssueBuffer(std::uint32_t slot,
                                                                         VkBuffer buffer,
                                                                         VkDeviceSize offset,
                                                                         VkDeviceSize size,
                                                                         EVulkanResourceUsage access) const {
    VulkanComputeBufferBinding result;
    result.m_binding = slot;
    result.m_buffer = buffer;
    result.m_offset = offset;
    result.m_size = size;
    result.m_access = access;
    result.m_lease = IssueLease();
    return result;
}

VulkanComputeImageBinding VulkanComputeRepresentationOwner::IssueImage(std::uint32_t slot,
                                                                       VkImage image,
                                                                       VkImageSubresourceRange range,
                                                                       EVulkanResourceUsage access) const {
    VulkanComputeImageBinding result;
    result.m_binding = slot;
    result.m_image = image;
    result.m_range = range;
    result.m_access = access;
    result.m_lease = IssueLease();
    return result;
}

VulkanComputeDescriptorSetBinding
VulkanComputeRepresentationOwner::IssueSet(VkDescriptorSet set,
                                           VkDescriptorSetLayout layout,
                                           std::span<const VulkanComputeBufferBinding> buffers,
                                           std::span<const VulkanComputeImageBinding> images) const {
    VulkanComputeDescriptorSetBinding result;
    result.m_set = set;
    result.m_layout = layout;
    result.m_buffers.assign(buffers.begin(), buffers.end());
    result.m_images.assign(images.begin(), images.end());
    result.m_lease = IssueLease();
    return result;
}

VulkanComputeRecording::VulkanComputeRecording(VkCommandBuffer commands,
                                               VulkanComputeDomain domain,
                                               const NGraphics::GraphicsShaderComputeCapabilities& capabilities,
                                               VulkanResourceStateTracker& states,
                                               bool allowRendering)
    : m_published(states)
    , m_commands(commands)
    , m_domain(domain)
    , m_allowRendering(allowRendering)
    , m_capabilities(capabilities) {
    if (commands == VK_NULL_HANDLE || domain.Device == VK_NULL_HANDLE || domain.Epoch == 0 ||
        domain.QueueFamily == VK_QUEUE_FAMILY_IGNORED) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid command recording domain");
    }
    if (states.m_recording.test_and_set()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Resource states already have a recording writer");
    }
    try {
        m_local.m_images = states.m_images;
        m_local.m_buffers = states.m_buffers;
    } catch (...) {
        states.m_recording.clear();
        throw;
    }
}

VkCommandBuffer VulkanComputeRecording::CommandsForRendering() const {
    EnsureIdle();
    if (!m_allowRendering) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Compute worker secondary cannot begin rendering");
    }
    return m_commands;
}

VulkanComputeRecording::~VulkanComputeRecording() {
    m_owners.clear();
    m_published.m_recording.clear();
}

void VulkanComputeRecording::EnsureIdle() const {
    EnsureOwner();
    if (m_active || m_failed || m_publishedOnce) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Command recording is not available");
    }
}

void VulkanComputeRecording::EnsureOwner() const {
    if (m_ownerLane != std::this_thread::get_id()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Compute recording belongs to another invocation lane");
    }
}

VulkanResourceStateTracker& VulkanComputeRecording::States() {
    EnsureIdle();
    return m_local;
}

const std::vector<std::shared_ptr<const void>>& VulkanComputeRecording::ResourceUses() const {
    EnsureIdle();
    return m_owners;
}

void VulkanComputeRecording::PublishAccepted() noexcept {
    if (m_active || m_failed || m_publishedOnce) {
        std::terminate();
    }
    m_published.m_images.swap(m_local.m_images);
    m_published.m_buffers.swap(m_local.m_buffers);
    m_publishedOnce = true;
    m_owners.clear();
}

void VulkanComputeRecording::EnterScope() {
    EnsureIdle();
    m_active = true;
}

void VulkanComputeRecording::ExitScope(bool failed) noexcept {
    m_failed |= failed;
    m_active = false;
}

void VulkanComputeRecording::ValidateLease(const VulkanComputeLease& lease) const {
    if (lease.Domain != m_domain || !lease.Owner || !lease.LiveGeneration || lease.Generation == 0 ||
        lease.LiveGeneration->load() != lease.Generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Foreign or stale compute representation");
    }
}

void VulkanComputeRecording::Retain(const VulkanComputeLease& lease) {
    m_owners.push_back(lease.Owner);
}

VulkanComputeScope::VulkanComputeScope(VulkanComputeRecording& recording)
    : m_commands(recording.m_commands)
    , m_recording(recording)
    , m_capabilities(recording.m_capabilities)
    , m_states(recording.States())
    , m_transaction(m_states.BeginTransaction()) {
    if (!m_capabilities.Compute || m_capabilities.MaxComputeWorkGroupCountX == 0 ||
        m_capabilities.MaxComputeWorkGroupCountY == 0 || m_capabilities.MaxComputeWorkGroupCountZ == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Compute recording is unavailable");
    }
    recording.EnterScope();
}

VulkanComputeScope::~VulkanComputeScope() {
    if (m_open) {
        m_recording.ExitScope(true);
    }
}

void VulkanComputeScope::EnsureOpen() const {
    m_recording.EnsureOwner();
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

void VulkanComputeScope::BindPipeline(const VulkanResolvedComputePipeline& pipeline) {
    EnsureOpen();
    m_recording.ValidateLease(pipeline.m_lease);
    if (pipeline.m_pipeline == VK_NULL_HANDLE || pipeline.m_layout == VK_NULL_HANDLE ||
        std::ranges::any_of(pipeline.m_requiredSets, [](const auto& set) { return set.Layout == VK_NULL_HANDLE; })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute pipeline binding");
    }
    try {
        std::vector<BoundSet> boundSets;
        boundSets.reserve(pipeline.m_requiredSets.size());
        for (const auto& set: pipeline.m_requiredSets) {
            std::vector<VulkanComputeBindingSlot> slots{set.StorageSlots.begin(), set.StorageSlots.end()};
            boundSets.push_back({.RequiredLayout = set.Layout,
                                 .RequiredSlots = std::move(slots),
                                 .IsBound = false,
                                 .Lease = {},
                                 .Buffers = {},
                                 .Images = {}});
        }
        m_recording.Retain(pipeline.m_lease);
        vkCmdBindPipeline(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.m_pipeline);
        m_layout = pipeline.m_layout;
        m_pipelineLease = pipeline.m_lease;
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
    if (m_layout == VK_NULL_HANDLE || setIndex >= m_boundSets.size() || binding.m_set == VK_NULL_HANDLE ||
        binding.m_layout != m_boundSets[setIndex].RequiredLayout) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor set or layout");
    }
    const auto& requiredSlots = m_boundSets[setIndex].RequiredSlots;
    if (binding.m_buffers.size() + binding.m_images.size() != requiredSlots.size()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Compute descriptor set has missing or extra storage slots");
    }
    for (const auto& slot: requiredSlots) {
        const auto matches = [&](const auto& bound) {
            return bound.m_binding == slot.Binding && bound.m_access == slot.Access;
        };
        const auto count = slot.Image ? std::ranges::count_if(binding.m_images, matches)
                                      : std::ranges::count_if(binding.m_buffers, matches);
        if (count != 1) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "Compute descriptor set has an incompatible storage slot");
        }
    }
    m_recording.ValidateLease(binding.m_lease);
    for (const auto& buffer: binding.m_buffers) {
        m_recording.ValidateLease(buffer.m_lease);
        CheckStorageUsage(buffer.m_access);
        if (buffer.m_buffer == VK_NULL_HANDLE || buffer.m_size == 0 ||
            (buffer.m_size != VK_WHOLE_SIZE &&
             buffer.m_offset > std::numeric_limits<VkDeviceSize>::max() - buffer.m_size)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor buffer");
        }
    }
    for (const auto& image: binding.m_images) {
        m_recording.ValidateLease(image.m_lease);
        CheckStorageUsage(image.m_access);
        if (image.m_image == VK_NULL_HANDLE || image.m_range.aspectMask == 0 || image.m_range.levelCount == 0 ||
            image.m_range.layerCount == 0 || image.m_range.levelCount == VK_REMAINING_MIP_LEVELS ||
            image.m_range.layerCount == VK_REMAINING_ARRAY_LAYERS) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid compute descriptor image");
        }
    }
    try {
        BoundSet snapshot;
        snapshot.IsBound = true;
        snapshot.Lease = binding.m_lease;
        snapshot.Buffers.assign(binding.m_buffers.begin(), binding.m_buffers.end());
        snapshot.Images.assign(binding.m_images.begin(), binding.m_images.end());
        m_recording.Retain(binding.m_lease);
        for (const auto& buffer: binding.m_buffers) {
            m_recording.Retain(buffer.m_lease);
        }
        for (const auto& image: binding.m_images) {
            m_recording.Retain(image.m_lease);
        }
        vkCmdBindDescriptorSets(m_commands,
                                VK_PIPELINE_BIND_POINT_COMPUTE,
                                m_layout,
                                setIndex,
                                1,
                                &binding.m_set,
                                0,
                                nullptr);
        auto& current = m_boundSets[setIndex];
        current.IsBound = snapshot.IsBound;
        current.Lease = std::move(snapshot.Lease);
        current.Buffers.swap(snapshot.Buffers);
        current.Images.swap(snapshot.Images);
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
            if (resource.m_buffer == buffer && resource.m_offset == offset && resource.m_size == size &&
                resource.m_access == usage) {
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
            if (resource.m_image == image && SameRange(resource.m_range, range) && resource.m_access == usage) {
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
    if (std::ranges::any_of(m_imageUses, [&](const auto& use) {
            const auto& other = use.SubresourceRange;
            const auto overlaps =
                    [](std::uint32_t left, std::uint32_t leftCount, std::uint32_t right, std::uint32_t rightCount) {
                        return left < std::uint64_t{right} + rightCount && right < std::uint64_t{left} + leftCount;
                    };
            return use.Image == image && (other.aspectMask & range.aspectMask) != 0 &&
                   overlaps(other.baseMipLevel, other.levelCount, range.baseMipLevel, range.levelCount) &&
                   overlaps(other.baseArrayLayer, other.layerCount, range.baseArrayLayer, range.layerCount);
        })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Overlapping compute image declarations");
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

void VulkanComputeScope::ValidateDispatchBindings() const {
    m_recording.ValidateLease(m_pipelineLease);
    for (const auto& bound: m_boundSets) {
        if (!bound.IsBound) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Required compute descriptor set is not bound");
        }
        m_recording.ValidateLease(bound.Lease);
        for (const auto& resource: bound.Buffers) {
            m_recording.ValidateLease(resource.m_lease);
            if (!std::ranges::any_of(m_bufferUses, [&](const auto& use) {
                    return use.Buffer == resource.m_buffer && use.Offset == resource.m_offset &&
                           use.Size == resource.m_size && resource.m_access == use.Usage;
                })) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Bound compute buffer was not declared");
            }
        }
        for (const auto& resource: bound.Images) {
            m_recording.ValidateLease(resource.m_lease);
            if (!std::ranges::any_of(m_imageUses, [&](const auto& use) {
                    return use.Image == resource.m_image && SameRange(use.SubresourceRange, resource.m_range) &&
                           resource.m_access == use.Usage;
                })) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Bound compute image was not declared");
            }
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
    ValidateDispatchBindings();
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
    m_recording.ExitScope(false);
}

} // namespace NVulkan

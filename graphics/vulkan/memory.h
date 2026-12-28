#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include <vulkan.h>

VK_DEFINE_HANDLE(VmaAllocator)
VK_DEFINE_HANDLE(VmaAllocation)

#include <GraphicsEngine/graphics/buffer.h>
#include <GraphicsEngine/graphics/image.h>
#include <GraphicsEngine/graphics/memory_budget.h>
#include <GraphicsEngine/graphics/vulkan/resource_state.h>
#include <GraphicsEngine/lib/common/wrapper/non_copyable.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NVulkan {

class VulkanDevice;

namespace NInternal {

struct VulkanBufferDestructionObserverState;

class VulkanBufferDestructionObserver final: public NCommon::NonCopyable {
public:
    VulkanBufferDestructionObserver();
    ~VulkanBufferDestructionObserver();

    [[nodiscard]] bool Observe(VkBuffer buffer);
    [[nodiscard]] std::uint64_t GetDestroyCount(VkBuffer buffer) const;
    [[nodiscard]] bool HasFailure() const;
    [[nodiscard]] bool IsRegistered() const;

private:
    friend class ScopedVulkanDeviceFunctionResolver;

    void Register(VkDevice device, PFN_vkDestroyBuffer original, PFN_vkGetDeviceProcAddr resolver);
    void Fail();

private:
    std::shared_ptr<VulkanBufferDestructionObserverState> m_state;
};

class ScopedVulkanDeviceFunctionResolver final: public NCommon::NonTransferable {
public:
    ScopedVulkanDeviceFunctionResolver(VulkanBufferDestructionObserver& observer,
                                       PFN_vkGetDeviceProcAddr originalResolver);
    ~ScopedVulkanDeviceFunctionResolver();

    [[nodiscard]] static PFN_vkGetDeviceProcAddr GetResolver() noexcept;
    [[nodiscard]] static PFN_vkDestroyBuffer GetDestroyBuffer(VkDevice device);

private:
    static PFN_vkVoidFunction VKAPI_CALL ResolveDeviceFunction(VkDevice device, const char* name);
    static void VKAPI_CALL DestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator);

private:
    VulkanBufferDestructionObserver* m_observer = nullptr;
    PFN_vkGetDeviceProcAddr m_originalResolver = nullptr;
    ScopedVulkanDeviceFunctionResolver* m_previous = nullptr;
};

} // namespace NInternal

class VulkanMemoryAllocator final: public NCommon::NonTransferable {
public:
    VulkanMemoryAllocator(VkInstance instance,
                          VkPhysicalDevice physicalDevice,
                          const VulkanDevice& device,
                          VulkanResourceStateTracker& resourceStates);

    ~VulkanMemoryAllocator();

    [[nodiscard]] std::vector<NGraphics::MemoryHeapBudget> SampleHeapBudgets(bool hasDriverBudget) const;
    [[nodiscard]] VmaAllocator GetHandle() const noexcept;
    [[nodiscard]] const VulkanDevice& GetDevice() const noexcept;
    [[nodiscard]] VulkanResourceStateTracker& GetResourceStates() const noexcept;

private:
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    const VulkanDevice& m_device;
    VulkanResourceStateTracker& m_resourceStates;
};

class VulkanBufferAllocation final: public NCommon::NonCopyable {
public:
    VulkanBufferAllocation() = default;
    VulkanBufferAllocation(VmaAllocator allocator,
                           VulkanResourceStateTracker& resourceStates,
                           VkBuffer buffer,
                           VmaAllocation allocation,
                           std::uint64_t sizeBytes,
                           VkBufferUsageFlags usage);
    VulkanBufferAllocation(VulkanBufferAllocation&& other) noexcept;
    VulkanBufferAllocation& operator=(VulkanBufferAllocation&& other) noexcept;
    ~VulkanBufferAllocation();

    [[nodiscard]] VkBuffer GetBuffer() const noexcept;
    [[nodiscard]] std::uint64_t GetSizeBytes() const noexcept;
    [[nodiscard]] VkBufferUsageFlags GetUsage() const noexcept;
    [[nodiscard]] std::uint64_t GetAllocationSizeBytes() const noexcept;
    [[nodiscard]] bool IsValid() const noexcept;
    [[nodiscard]] bool BelongsTo(const VulkanMemoryAllocator& allocator) const noexcept;

    [[nodiscard]] void* Map();
    void Flush(std::uint64_t offsetBytes, std::uint64_t sizeBytes);
    void Invalidate(std::uint64_t offsetBytes, std::uint64_t sizeBytes);
    void Unmap() noexcept;

    [[nodiscard]] std::shared_ptr<void> GetRetentionToken() const noexcept;

private:
    struct Lifetime;

    void Reset() noexcept;

private:
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    std::shared_ptr<Lifetime> m_lifetime;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VmaAllocation m_allocation = VK_NULL_HANDLE;
    std::uint64_t m_sizeBytes = 0;
    VkBufferUsageFlags m_usage = 0;
    bool m_mapped = false;
};

class VulkanImageAllocation final: public NCommon::NonCopyable {
public:
    VulkanImageAllocation() = default;
    VulkanImageAllocation(VmaAllocator allocator,
                          VulkanResourceStateTracker& resourceStates,
                          VkImage image,
                          VmaAllocation allocation,
                          const NGraphics::ImageDescriptor& descriptor,
                          VkImageUsageFlags usage);
    VulkanImageAllocation(VulkanImageAllocation&& other) noexcept;
    VulkanImageAllocation& operator=(VulkanImageAllocation&& other) noexcept;
    ~VulkanImageAllocation();

    [[nodiscard]] VkImage GetImage() const noexcept;
    [[nodiscard]] const NGraphics::ImageDescriptor& GetDescriptor() const noexcept;
    [[nodiscard]] VkImageUsageFlags GetUsage() const noexcept;
    [[nodiscard]] std::uint64_t GetAllocationSizeBytes() const noexcept;
    [[nodiscard]] bool IsValid() const noexcept;
    [[nodiscard]] bool BelongsTo(const VulkanMemoryAllocator& allocator) const noexcept;

    [[nodiscard]] std::shared_ptr<void> GetRetentionToken() const noexcept;

private:
    struct Lifetime;

    void Reset() noexcept;

private:
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    std::shared_ptr<Lifetime> m_lifetime;
    VkImage m_image = VK_NULL_HANDLE;
    VmaAllocation m_allocation = VK_NULL_HANDLE;
    NGraphics::ImageDescriptor m_descriptor;
    VkImageUsageFlags m_usage = 0;
};

[[nodiscard]] VulkanBufferAllocation CreateVulkanBuffer(VulkanMemoryAllocator& allocator,
                                                        const NGraphics::BufferDescriptor& descriptor);

[[nodiscard]] VulkanBufferAllocation CreateVulkanStagingBuffer(VulkanMemoryAllocator& allocator,
                                                               std::uint64_t sizeBytes);

[[nodiscard]] VulkanImageAllocation CreateVulkanImage(VulkanMemoryAllocator& allocator,
                                                      const NGraphics::ImageDescriptor& descriptor);

} // namespace NVulkan

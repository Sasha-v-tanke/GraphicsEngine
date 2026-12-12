#pragma once

#include <graphics/buffer.h>
#include <graphics/image.h>

namespace NGraphics {
class Graphics;
}

namespace NVulkan {

class VulkanBufferAllocation;
class VulkanDevice;
class VulkanImageAllocation;
class VulkanMemoryAllocator;
class VulkanSubmissionManager;

struct VulkanPresentationContext {
    const VulkanDevice& Device;
    VulkanMemoryAllocator& Allocator;
    VulkanSubmissionManager& Submissions;
};

// Internal recording access to the presentation Graphics resource owner. All
// borrows are confined to its owner thread and must not outlive the resource.
class VulkanPresentationAccess final {
public:
    [[nodiscard]] static VulkanPresentationContext GetContext(NGraphics::Graphics& graphics);
    [[nodiscard]] static VulkanBufferAllocation& GetBuffer(NGraphics::Graphics& graphics,
                                                           NGraphics::BufferHandle buffer);
    [[nodiscard]] static const VulkanImageAllocation& GetImage(NGraphics::Graphics& graphics,
                                                               NGraphics::ImageHandle image);
};

} // namespace NVulkan

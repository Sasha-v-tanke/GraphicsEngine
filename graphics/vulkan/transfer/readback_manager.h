#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <thread>

#include <graphics/backend/backend.h>
#include <graphics/completion_set.h>
#include <graphics/readback.h>
#include <lib/common/resource_use_record.h>
#include <lib/common/wrapper/non_transferable.h>

namespace NGraphics {
class Graphics;
}

namespace NVulkan {

class VulkanBufferAllocation;
class VulkanImageAllocation;
class VulkanMemoryAllocator;
class VulkanSubmissionManager;

// The resource-owning backend supplies its existing native representations for
// IDs resolved through its own Graphics registry, on the graphics owner lane.
class IVulkanReadbackBackend: public NGraphics::NBackend::IGraphicsBackend {
public:
    [[nodiscard]] virtual std::uint64_t GetReadbackQueueEpoch() const noexcept = 0;
    [[nodiscard]] virtual const VulkanBufferAllocation& GetReadbackBuffer(std::uint64_t id) const = 0;
    [[nodiscard]] virtual const VulkanImageAllocation& GetReadbackImage(std::uint64_t id) const = 0;
};

// Owner lane only, serialized with all recording and state tracker mutations for
// this graphics queue. The sources must have been initialized on this queue.
// The allocator, tracker and device must outlive the submission manager's use
// retirement. Destroying this manager cancels observation and leaves GPU retirement
// to that submission manager.
class VulkanReadbackManager final: public NCommon::NonTransferable {
public:
    explicit VulkanReadbackManager(VulkanMemoryAllocator& allocator,
                                   VulkanSubmissionManager& submissions,
                                   const IVulkanReadbackBackend& backend,
                                   std::uint64_t maxPendingBytes = 64 * 1024 * 1024);
    ~VulkanReadbackManager();

    // Validation, budget exhaustion and failed admission throw before returning an operation.
    // An optional asset lease is retained alongside the native source.
    [[nodiscard]] NGraphics::ReadbackOperation ReadBuffer(const NGraphics::Graphics& graphics,
                                                          NGraphics::BufferHandle handle,
                                                          NGraphics::BufferReadbackRange range,
                                                          NCommon::ResourceUseRecord resourceUse = {});
    [[nodiscard]] NGraphics::ReadbackOperation ReadImage(const NGraphics::Graphics& graphics,
                                                         NGraphics::ImageHandle handle,
                                                         NGraphics::ImageReadbackSubresource subresource,
                                                         NCommon::ResourceUseRecord resourceUse = {});
    // Progress is explicit and never waits for GPU work. Retry transient query exceptions.
    void Poll();
    [[nodiscard]] std::uint64_t GetPendingBytes() const;
    [[nodiscard]] std::uint64_t GetMaxBufferBytes() const noexcept;

private:
    struct CommandPool;
    struct Job;
    struct PendingReadback;

    void CheckOwner() const;
    void CheckSourceEpoch(const NGraphics::Graphics& graphics) const;

    template<typename Record>
    [[nodiscard]] NGraphics::ReadbackOperation Submit(std::uint64_t sizeBytes,
                                                      std::shared_ptr<const void> source,
                                                      NCommon::ResourceUseRecord resourceUse,
                                                      Record record);

private:
    VulkanMemoryAllocator& m_allocator;
    VulkanSubmissionManager& m_submissions;
    const IVulkanReadbackBackend& m_backend;
    const std::uint64_t m_maxPendingBytes;
    const std::uint64_t m_completionOwner;
    const std::thread::id m_ownerThread;
    std::shared_ptr<CommandPool> m_commandPool;
    std::list<PendingReadback> m_pending;
    std::uint64_t m_maxBufferBytes = 0;
    std::uint64_t m_pendingBytes = 0;
};

} // namespace NVulkan

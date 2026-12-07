#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <thread>

#include <graphics/completion_set.h>
#include <graphics/readback.h>
#include <lib/common/resource_use_record.h>
#include <lib/common/wrapper/non_transferable.h>

namespace NVulkan {

class VulkanBufferAllocation;
class VulkanImageAllocation;
class VulkanMemoryAllocator;
class VulkanSubmissionManager;

// Owner lane only, serialized with all recording and state tracker mutations for
// this graphics queue. The sources must have been initialized on this queue.
// The allocator, tracker and device must outlive the submission manager's use
// retirement. Destroying this manager cancels observation and leaves GPU retirement
// to that submission manager.
class VulkanReadbackManager final: public NCommon::NonTransferable {
public:
    explicit VulkanReadbackManager(VulkanMemoryAllocator& allocator,
                                   VulkanSubmissionManager& submissions,
                                   std::uint64_t maxPendingBytes = 64 * 1024 * 1024);
    ~VulkanReadbackManager();

    // Validation, budget exhaustion and failed admission throw before returning an operation.
    // An optional asset lease is retained alongside the native source.
    [[nodiscard]] NGraphics::ReadbackOperation ReadBuffer(const VulkanBufferAllocation& source,
                                                          NGraphics::BufferReadbackRange range,
                                                          NCommon::ResourceUseRecord resourceUse = {});
    [[nodiscard]] NGraphics::ReadbackOperation ReadImage(const VulkanImageAllocation& source,
                                                         NGraphics::ImageReadbackSubresource subresource,
                                                         NCommon::ResourceUseRecord resourceUse = {});
    // Progress is explicit and never waits for GPU work. Retry transient query exceptions.
    void Poll();
    [[nodiscard]] std::uint64_t GetPendingBytes() const;

private:
    struct CommandPool;
    struct Job;
    struct PendingReadback;

    void CheckOwner() const;

    template<typename Record>
    [[nodiscard]] NGraphics::ReadbackOperation Submit(std::uint64_t sizeBytes,
                                                      std::shared_ptr<const void> source,
                                                      NCommon::ResourceUseRecord resourceUse,
                                                      Record record);

private:
    VulkanMemoryAllocator& m_allocator;
    VulkanSubmissionManager& m_submissions;
    const std::uint64_t m_maxPendingBytes;
    const std::uint64_t m_completionOwner;
    const std::thread::id m_ownerThread;
    std::shared_ptr<CommandPool> m_commandPool;
    std::list<PendingReadback> m_pending;
    std::uint64_t m_maxBufferBytes = 0;
    std::uint64_t m_pendingBytes = 0;
};

} // namespace NVulkan

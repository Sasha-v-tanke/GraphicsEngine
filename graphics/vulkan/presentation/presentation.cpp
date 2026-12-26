#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <vulkan.h>

#include <graphics/backend/backend.h>
#include <graphics/backend/completion_access.h>
#include <graphics/backend/factory.h>
#include <graphics/backend/readback_access.h>
#include <graphics/memory_budget.h>
#include <graphics/presentation.h>
#include <graphics/vulkan/clear_present_path.h>
#include <graphics/vulkan/glfw_surface.h>
#include <graphics/vulkan/memory/memory.h>
#include <graphics/vulkan/presentation/presentation_access.h>
#include <graphics/vulkan/transfer/readback_manager.h>
#include <graphics/vulkan/resource_conversion.h>
#include <graphics/vulkan/transfer/upload_manager.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NGraphics {
namespace {

thread_local bool inValidationHandler = false;

class ValidationHandlerScope {
public:
    ValidationHandlerScope()
        : m_previous(std::exchange(inValidationHandler, true)) {
    }

    ~ValidationHandlerScope() {
        inValidationHandler = m_previous;
    }

private:
    const bool m_previous;
};

NVulkan::VulkanInstanceConfig MakeInstanceConfig(const PresentationConfig& config) {
    return {
            .RequiredExtensions = NVulkan::NGlfw::GetRequiredInstanceExtensions(),
            .OptionalExtensions = {},
            .ValidationMode = config.RequireValidation ? NVulkan::EValidationMode::Required
                                                       : NVulkan::EValidationMode::EnabledIfAvailable,
            .EnableDebugUtils = true,
            .DebugMessageHandler =
                    [handler = config.ValidationErrorHandler](const NVulkan::VulkanDebugMessage& message) {
                        if (handler && (message.Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
                            const ValidationHandlerScope scope;
                            handler(message.Message);
                        }
                    },
    };
}

// Slots hold only native representations. The public Graphics registry owns
// logical identity and generations, including when a native slot is reused.
template<typename Allocation>
class NativeSlots {
public:
    std::uint64_t Insert(Allocation allocation, bool isTransient) {
        // Prepare the node while failure is still allowed. Destroy can detach it
        // without allocating even when the native slot is immediately reused.
        AllocationRecords prepared;
        prepared.push_back({.Owner = allocation.GetRetentionToken(), .Bytes = allocation.GetAllocationSizeBytes()});

        std::uint64_t id = m_free;
        if (id == 0) {
            m_slots.emplace_back();
            id = m_slots.size();
        }
        Slot& slot = m_slots[id - 1];
        m_free = slot.NextFree;
        slot.Object = std::move(allocation);
        slot.Record = prepared.begin();
        slot.IsTransient = isTransient;
        slot.NextFree = 0;
        m_live.splice(m_live.end(), prepared);
        return id;
    }

    [[nodiscard]] Allocation& Get(std::uint64_t id) {
        return m_slots[FindLiveSlot(id)].Object;
    }

    [[nodiscard]] const Allocation& Get(std::uint64_t id) const {
        return m_slots[FindLiveSlot(id)].Object;
    }

    void Retire(std::uint64_t id, std::optional<std::uint64_t> completedAfter) noexcept {
        if (completedAfter) {
            m_slots[id - 1].RetireAfter = completedAfter;
            ++m_pending;
        } else {
            Recycle(id);
        }
    }

    void Collect(const NVulkan::VulkanSubmissionManager& submissions) {
        PruneDetachedAllocations();
        for (std::size_t index = 0; m_pending != 0 && index < m_slots.size(); ++index) {
            const std::optional<std::uint64_t> after = m_slots[index].RetireAfter;
            if (after && submissions.GetCompletionStatus({.Value = *after}) != ECompletionStatus::PENDING) {
                Recycle(index + 1);
                --m_pending;
            }
        }
    }

    void PruneDetachedAllocations() {
        m_detached.remove_if([](const AllocationRecord& record) { return record.Owner.expired(); });
    }

    [[nodiscard]] bool HasDetachedAllocations() const noexcept {
        return !m_detached.empty();
    }

    void CountBytes(std::span<const std::weak_ptr<const void>> pendingOwners,
                    std::uint64_t& transient,
                    std::uint64_t& persistent,
                    std::uint64_t& retired) const {
        for (const Slot& slot: m_slots) {
            if (!slot.Object.IsValid()) {
                continue;
            }
            const std::uint64_t bytes = slot.Record->Bytes;
            if (slot.IsTransient) {
                transient += bytes;
            } else {
                persistent += bytes;
            }
            if (slot.RetireAfter) {
                retired += bytes;
            }
        }
        for (const AllocationRecord& record: m_detached) {
            // Each record represents one native allocation, even when several
            // submissions or aliased leases hold the same shared owner.
            if (std::ranges::binary_search(pendingOwners, record.Owner, std::owner_less<>{})) {
                retired += record.Bytes;
            }
        }
    }

private:
    [[nodiscard]] std::size_t FindLiveSlot(std::uint64_t id) const {
        if (id == 0 || id > m_slots.size() || !m_slots[id - 1].Object.IsValid() ||
            m_slots[id - 1].RetireAfter.has_value()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan resource slot is not live");
        }
        return static_cast<std::size_t>(id - 1);
    }

    void Recycle(std::uint64_t id) noexcept {
        Slot& slot = m_slots[id - 1];
        slot.Object = {};
        slot.RetireAfter.reset();
        if (slot.Record->Owner.expired()) {
            m_live.erase(slot.Record);
        } else {
            m_detached.splice(m_detached.end(), m_live, slot.Record);
        }
        slot.Record = {};
        slot.NextFree = m_free;
        m_free = id;
    }

private:
    struct AllocationRecord {
        std::weak_ptr<const void> Owner;
        std::uint64_t Bytes = 0;
    };
    using AllocationRecords = std::list<AllocationRecord>;

    struct Slot {
        Allocation Object;
        AllocationRecords::iterator Record;
        bool IsTransient = false;
        std::optional<std::uint64_t> RetireAfter = {};
        std::uint64_t NextFree = 0;
    };

    AllocationRecords m_live;
    AllocationRecords m_detached;
    std::deque<Slot> m_slots;
    std::uint64_t m_free = 0;
    std::size_t m_pending = 0;
};

} // namespace
} // namespace NGraphics

namespace NGraphics::NBackend {

class PresentationBackend final: public NVulkan::IVulkanReadbackBackend {
public:
    PresentationBackend(NWindow::Window& window, const PresentationConfig& config)
        : m_instance(MakeInstanceConfig(config))
        , m_surface(m_instance, window)
        , m_physicalDevice(NVulkan::SelectVulkanPhysicalDevice(m_instance, m_surface.GetHandle()))
        , m_device(m_physicalDevice)
        , m_allocator(m_instance.GetHandle(), m_physicalDevice.Handle, m_device, m_resourceStates)
        , m_swapchain(m_device, m_physicalDevice, m_surface.GetHandle(), window.GetFramebufferSize())
        , m_path(m_device, m_swapchain, config.MaxActiveFrames)
        , m_readbacks(m_allocator, m_path.m_submissions, *this)
        , m_uploads(m_device, m_allocator, m_path.m_submissions, m_resourceStates)
        , m_capabilities(m_device.GetGraphicsCapabilities()) {
        m_capabilities.MaxFramesInFlight = static_cast<std::uint32_t>(config.MaxActiveFrames);
    }

    [[nodiscard]] const GraphicsCapabilities& GetCapabilities() const noexcept override {
        return m_capabilities;
    }

    [[nodiscard]] MemoryBudgetSnapshot SampleMemoryBudget() const override {
        CheckResourceOwner();
        if (inValidationHandler) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Cannot sample memory from a validation callback");
        }
        if (m_path.m_submissions.IsDeviceLost()) {
            return {};
        }

        std::vector<std::weak_ptr<const void>> pendingOwners;
        if (m_buffers.HasDetachedAllocations() || m_images.HasDetachedAllocations()) {
            pendingOwners = m_path.m_submissions.CopyPendingResourceOwners();
            std::ranges::sort(pendingOwners, std::owner_less<>{});
        }
        if (m_path.m_submissions.IsDeviceLost()) {
            return {};
        }
        const std::vector<std::string>& extensions = m_physicalDevice.Capabilities.Extensions;
        const bool hasDriverBudget =
                std::ranges::find(extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) != extensions.end();
        MemoryBudgetSnapshot sample;
        sample.Heaps = m_allocator.SampleHeapBudgets(hasDriverBudget);
        sample.StagingPending.CurrentBytes = m_uploads.GetStatistics().PendingBytes + m_readbacks.GetPendingBytes();

        std::uint64_t transient = 0;
        std::uint64_t persistent = 0;
        std::uint64_t retired = 0;
        m_buffers.CountBytes(pendingOwners, transient, persistent, retired);
        m_images.CountBytes(pendingOwners, transient, persistent, retired);
        sample.Transient.CurrentBytes = transient;
        sample.Persistent.CurrentBytes = persistent;
        sample.RetiredAwaitingCompletion.CurrentBytes = retired;
        return sample;
    }

    std::uint64_t SubmitFrame(FrameSubmission) override {
        Unsupported();
    }

    NBackend::BackendFrameResult TrySubmitFrame(FrameSubmission submission) override {
        if (submission.FrameSlotIndex != submission.FrameIndex % m_capabilities.MaxFramesInFlight ||
            !submission.RequiresPresentation || !submission.ResourceUseRecords.empty()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid clear-only presentation submission");
        }
        NBackend::BackendFrameResult result;
        try {
            (void)m_path.PollCompletedFrames();
            CollectRetired();
            VkClearColorValue color{};
            for (std::size_t index = 0; index < submission.ClearColor.size(); ++index) {
                color.float32[index] = submission.ClearColor[index];
            }
            const auto rendered = m_path.Render(submission.FrameIndex,
                                                color,
                                                [&result](NVulkan::VulkanQueueCompletion completion) noexcept {
                                                    result.CompletionValue = completion.Value;
                                                });
            switch (rendered.Status) {
            case NVulkan::EVulkanClearPresentStatus::PRESENTED:
                result.Status = EFrameSubmissionStatus::PRESENTED;
                break;
            case NVulkan::EVulkanClearPresentStatus::NOT_READY:
                result.Status = EFrameSubmissionStatus::NOT_READY;
                break;
            case NVulkan::EVulkanClearPresentStatus::OUT_OF_DATE:
                result.Status = EFrameSubmissionStatus::OUT_OF_DATE;
                break;
            case NVulkan::EVulkanClearPresentStatus::SUSPENDED:
                result.Status = EFrameSubmissionStatus::SUSPENDED;
                break;
            }
        } catch (...) {
            result.Status = EFrameSubmissionStatus::FAILED;
            result.Failure = std::current_exception();
        }
        return result;
    }

    void SetPresentationSize(int width, int height) override {
        m_path.SetFramebufferSize({.Width = width, .Height = height});
    }

    [[nodiscard]] bool IsCompleted(std::uint64_t value) const override {
        return m_path.IsCompleted({.Value = value});
    }

    [[nodiscard]] ECompletionStatus GetCompletionStatus(CompletionPoint point) const override {
        ValidateQueue(point);
        return m_path.GetCompletionStatus({.Value = point.GetValue()});
    }

    [[nodiscard]] ESubmissionDrainStatus DrainSubmissions(const CompletionSet& completion) override {
        for (const CompletionPoint point: completion.GetPoints()) {
            ValidateQueue(point);
        }
        return m_path.DrainSubmissions();
    }

    [[nodiscard]] std::uint64_t GetGraphicsQueueEpoch() const noexcept override {
        return m_path.m_submissions.GetQueueEpoch();
    }

    std::uint64_t UploadImages(std::span<const ImageUploadCopy> copies) override {
        CheckResourceOwner();
        std::vector<NVulkan::VulkanImageCopy> nativeCopies;
        nativeCopies.reserve(copies.size());
        for (const ImageUploadCopy& copy: copies) {
            const ImageUpload& upload = *copy.Upload;
            nativeCopies.push_back({
                    .Destination = &m_images.Get(upload.Destination.GetValue()),
                    .Bytes = upload.Bytes,
                    .Region = upload.Region,
                    .Layout = copy.Layout,
                    .InitialUsage = upload.InitialUsage,
                    .FinalUsage = NVulkan::ToVulkanUploadUsage(upload.FinalUsage),
                    .IsFirstInSubresource = copy.IsFirstInSubresource,
                    .IsLastInSubresource = copy.IsLastInSubresource,
            });
        }
        const NVulkan::VulkanQueueCompletion completion = m_uploads.UploadSubresources(nativeCopies);
        PruneDetachedAllocations();
        return completion.Value;
    }

    void PollUploads() override {
        m_uploads.ReleaseCompleted();
        CollectRetired();
    }

    void CheckResourceOwner() const override {
        if (std::this_thread::get_id() != m_ownerThread) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "Vulkan resources require their graphics owner thread");
        }
    }

    std::uint64_t CreateBuffer(const BufferDescriptor& descriptor) override {
        if (descriptor.SizeBytes > m_readbacks.GetMaxBufferBytes()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan buffer size exceeds the device limit");
        }
        return m_buffers.Insert(NVulkan::CreateVulkanBuffer(m_allocator, descriptor),
                                descriptor.Lifetime == EBufferLifetime::FrameLocal);
    }
    void DestroyBuffer(std::uint64_t id, std::optional<std::uint64_t> after) noexcept override {
        m_buffers.Retire(id, after);
    }

    ReadbackOperation ReadBuffer(const Graphics& graphics,
                                 BufferHandle buffer,
                                 BufferReadbackRange range,
                                 NCommon::ResourceUseRecord&& resourceUse) override {
        ReadbackOperation operation = m_readbacks.ReadBuffer(graphics, buffer, range, std::move(resourceUse));
        PruneDetachedAllocations();
        return operation;
    }

    ReadbackOperation ReadImage(const Graphics& graphics,
                                ImageHandle image,
                                ImageReadbackSubresource subresource,
                                NCommon::ResourceUseRecord&& resourceUse) override {
        ReadbackOperation operation = m_readbacks.ReadImage(graphics, image, subresource, std::move(resourceUse));
        PruneDetachedAllocations();
        return operation;
    }

    void PollReadbacks() override {
        m_readbacks.Poll();
        CollectRetired();
    }

    std::uint64_t GetReadbackQueueEpoch() const noexcept override {
        return m_path.m_submissions.GetQueueEpoch();
    }

    const NVulkan::VulkanBufferAllocation& GetReadbackBuffer(std::uint64_t id) const override {
        return m_buffers.Get(id);
    }

    const NVulkan::VulkanImageAllocation& GetReadbackImage(std::uint64_t id) const override {
        return m_images.Get(id);
    }

    std::uint64_t CreateGraphicsPipeline(const GraphicsPipelineDescriptor&) override {
        Unsupported();
    }
    void DestroyGraphicsPipeline(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateImage(const ImageDescriptor& descriptor) override {
        VkImageFormatProperties properties{};
        const VkResult result = vkGetPhysicalDeviceImageFormatProperties(
                m_physicalDevice.Handle,
                NVulkan::ToVulkanFormat(descriptor.Format),
                VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL,
                NVulkan::ToVulkanImageUsage(descriptor.Usage),
                descriptor.CubeCompatible ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0U,
                &properties);
        if (result == VK_ERROR_FORMAT_NOT_SUPPORTED) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Vulkan image format or usage is unsupported");
        }
        if (result != VK_SUCCESS) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Failed to query Vulkan image format properties");
        }
        if (descriptor.Extent.Width > properties.maxExtent.width ||
            descriptor.Extent.Height > properties.maxExtent.height || descriptor.MipLevels > properties.maxMipLevels ||
            descriptor.ArrayLayers > properties.maxArrayLayers) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Vulkan image dimensions exceed device limits");
        }
        return m_images.Insert(NVulkan::CreateVulkanImage(m_allocator, descriptor),
                               descriptor.Lifetime == EImageLifetime::FrameLocal);
    }
    void DestroyImage(std::uint64_t id, std::optional<std::uint64_t> after) noexcept override {
        m_images.Retire(id, after);
    }
    std::uint64_t CreateImageView(const ImageViewDescriptor&) override {
        Unsupported();
    }
    void DestroyImageView(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateSampler(const SamplerDescriptor&) override {
        Unsupported();
    }
    void DestroySampler(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

private:
    friend class NVulkan::VulkanPresentationAccess;

    void ValidateQueue(CompletionPoint point) const {
        if (CompletionAccess::GetQueue(point) != 1 ||
            CompletionAccess::GetQueueEpoch(point) != GetGraphicsQueueEpoch()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Foreign or stale Vulkan graphics queue");
        }
    }

    void PruneDetachedAllocations() {
        m_buffers.PruneDetachedAllocations();
        m_images.PruneDetachedAllocations();
    }

    void CollectRetired() {
        m_buffers.Collect(m_path.m_submissions);
        m_images.Collect(m_path.m_submissions);
    }

    [[nodiscard]] NVulkan::VulkanPresentationContext GetContext() {
        return {.Device = m_device, .Allocator = m_allocator, .Submissions = m_path.m_submissions};
    }

    [[noreturn]] static void Unsupported() {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED,
                              "Clear-only backend requires TrySubmitFrame; resources require graph execution");
    }

private:
    const std::thread::id m_ownerThread = std::this_thread::get_id();
    NVulkan::VulkanInstance m_instance;
    NVulkan::NGlfw::VulkanSurface m_surface;
    NVulkan::VulkanPhysicalDeviceSelection m_physicalDevice;
    NVulkan::VulkanDevice m_device;
    // The path drains submissions after m_readbacks cancels its pending handles
    // and before native allocations and their tracker are destroyed.
    NVulkan::VulkanResourceStateTracker m_resourceStates;
    NVulkan::VulkanMemoryAllocator m_allocator;
    NativeSlots<NVulkan::VulkanBufferAllocation> m_buffers;
    NativeSlots<NVulkan::VulkanImageAllocation> m_images;
    NVulkan::VulkanSwapchain m_swapchain;
    NVulkan::VulkanClearPresentPath m_path;
    NVulkan::VulkanReadbackManager m_readbacks;
    NVulkan::VulkanUploadManager m_uploads;
    GraphicsCapabilities m_capabilities;
};
} // namespace NGraphics::NBackend

namespace NGraphics {

std::unique_ptr<Graphics> CreatePresentationGraphics(NWindow::Window& window, const PresentationConfig& config) {
    if (config.MaxActiveFrames == 0 || config.MaxActiveFrames > std::numeric_limits<std::uint32_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid presentation frame count");
    }
    // Graphics is nonmovable; direct new preserves guaranteed copy elision.
    // NOLINTNEXTLINE(modernize-make-unique)
    return std::unique_ptr<Graphics>{new Graphics{
            NBackend::CreateGraphicsForBackend(std::make_unique<NBackend::PresentationBackend>(window, config))}};
}
} // namespace NGraphics

namespace NVulkan {
namespace {

NGraphics::NBackend::PresentationBackend& GetBackend(NGraphics::Graphics& graphics) {
    auto* backend = dynamic_cast<NGraphics::NBackend::PresentationBackend*>(
            &NGraphics::NBackend::ReadbackAccess::GetBackend(graphics));
    if (backend == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Graphics does not own a Vulkan presentation backend");
    }
    backend->CheckResourceOwner();
    return *backend;
}

} // namespace

VulkanPresentationContext VulkanPresentationAccess::GetContext(NGraphics::Graphics& graphics) {
    return GetBackend(graphics).GetContext();
}

VulkanBufferAllocation& VulkanPresentationAccess::GetBuffer(NGraphics::Graphics& graphics,
                                                            NGraphics::BufferHandle buffer) {
    NGraphics::NBackend::PresentationBackend& backend = GetBackend(graphics);
    const std::uint64_t id = NGraphics::NBackend::ReadbackAccess::ResolveBuffer(graphics, backend, buffer);
    return backend.m_buffers.Get(id);
}

const VulkanImageAllocation& VulkanPresentationAccess::GetImage(NGraphics::Graphics& graphics,
                                                                NGraphics::ImageHandle image) {
    NGraphics::NBackend::PresentationBackend& backend = GetBackend(graphics);
    const std::uint64_t id = NGraphics::NBackend::ReadbackAccess::ResolveImage(graphics, backend, image);
    return backend.GetReadbackImage(id);
}

} // namespace NVulkan

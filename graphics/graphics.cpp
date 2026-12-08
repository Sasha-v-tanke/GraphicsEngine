#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <graphics/backend/backend.h>
#include <graphics/backend/completion_access.h>
#include <graphics/backend/factory.h>
#include <graphics/backend/image_upload_layout.h>
#include <graphics/backend/readback_access.h>
#include <graphics/graphics.h>
#include <graphics/memory_budget.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NGraphics {

namespace {

constexpr BufferUsageFlags KNOWN_BUFFER_USAGE_MASK =
        BufferUsage(EBufferUsage::TransferSource) | BufferUsage(EBufferUsage::TransferDestination) |
        BufferUsage(EBufferUsage::Vertex) | BufferUsage(EBufferUsage::Index) | BufferUsage(EBufferUsage::Uniform) |
        BufferUsage(EBufferUsage::Storage) | BufferUsage(EBufferUsage::StorageRead) |
        BufferUsage(EBufferUsage::StorageWrite);

constexpr BufferAccessFlags KNOWN_BUFFER_ACCESS_MASK =
        BufferAccess(EBufferAccess::CpuRead) | BufferAccess(EBufferAccess::CpuWrite) |
        BufferAccess(EBufferAccess::GpuRead) | BufferAccess(EBufferAccess::GpuWrite);

constexpr ImageUsageFlags KNOWN_IMAGE_USAGE_MASK =
        ImageUsage(EImageUsage::TransferSource) | ImageUsage(EImageUsage::TransferDestination) |
        ImageUsage(EImageUsage::Sampled) | ImageUsage(EImageUsage::ColorAttachment) |
        ImageUsage(EImageUsage::DepthStencilAttachment) | ImageUsage(EImageUsage::StorageRead) |
        ImageUsage(EImageUsage::StorageWrite);

constexpr ImageAccessFlags KNOWN_IMAGE_ACCESS_MASK =
        ImageAccess(EImageAccess::GpuRead) | ImageAccess(EImageAccess::GpuWrite);

constexpr ImageAspectFlags KNOWN_IMAGE_ASPECT_MASK =
        ImageAspect(EImageAspect::Color) | ImageAspect(EImageAspect::Depth);

[[nodiscard]] bool IsDepthFormat(EImageFormat format) noexcept {
    return format == EImageFormat::D32_FLOAT;
}

[[nodiscard]] ImageAspectFlags ExpectedImageAspect(EImageFormat format) noexcept {
    if (IsDepthFormat(format)) {
        return ImageAspect(EImageAspect::Depth);
    }

    return ImageAspect(EImageAspect::Color);
}

[[nodiscard]] std::uint32_t CalculateMaxMipLevels(const ImageExtent& extent) noexcept {
    std::uint32_t maxDimension = extent.Width;

    if (extent.Height > maxDimension) {
        maxDimension = extent.Height;
    }

    if (extent.Depth > maxDimension) {
        maxDimension = extent.Depth;
    }

    std::uint32_t levels = 1;

    while (maxDimension > 1) {
        maxDimension /= 2;
        ++levels;
    }

    return levels;
}

void UpdateHighWater(MemoryByteCounter& counter, const MemoryByteCounter& previous = {}) {
    counter.HighWaterBytes = std::max(std::max(counter.CurrentBytes, counter.HighWaterBytes), previous.HighWaterBytes);
}

class BackendObjectCreationGuard final {
public:
    using DestroyFunction = void (NBackend::IGraphicsBackend::*)(std::uint64_t, std::optional<std::uint64_t>) noexcept;

    BackendObjectCreationGuard(NBackend::IGraphicsBackend& backend,
                               std::uint64_t value,
                               DestroyFunction destroyFunction) noexcept
        : m_backend(backend)
        , m_value(value)
        , m_destroyFunction(destroyFunction) {
    }

    ~BackendObjectCreationGuard() noexcept {
        if (m_active) {
            (m_backend.*m_destroyFunction)(m_value, std::nullopt);
        }
    }

    void Release() noexcept {
        m_active = false;
    }

private:
    NBackend::IGraphicsBackend& m_backend;
    std::uint64_t m_value = 0;
    DestroyFunction m_destroyFunction;
    bool m_active = true;
};

} // namespace

Graphics::Graphics(const GraphicsConfig& config)
    : Graphics(NBackend::CreateGraphicsBackend(config), config.RequiredCapabilities) {
}

Graphics::Graphics(std::unique_ptr<NBackend::IGraphicsBackend> backend,
                   const RequiredGraphicsCapabilities& requiredCapabilities)
    : m_backend(std::move(backend))
    , m_ownerId(AcquireOwnerId()) {
    if (m_backend == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend is null");
    }

    m_capabilities = m_backend->GetCapabilities();
    if (!SatisfiesRequirements(m_capabilities, requiredCapabilities)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Graphics backend does not satisfy required capabilities");
    }
}

Graphics::~Graphics() = default;

const GraphicsCapabilities& Graphics::GetCapabilities() const noexcept {
    return m_capabilities;
}

void Graphics::RefreshMemoryBudget() {
    if (std::this_thread::get_id() != m_ownerThread || m_refreshingMemoryBudget) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Memory budget refresh requires the Graphics owner thread and cannot be reentered");
    }
    struct RefreshScope {
        bool& Refreshing;

        ~RefreshScope() {
            Refreshing = false;
        }
    };
    m_refreshingMemoryBudget = true;
    const RefreshScope scope{m_refreshingMemoryBudget};

    const std::uint64_t epoch = m_backend->GetGraphicsQueueEpoch();
    MemoryBudgetSnapshot sample = m_backend->SampleMemoryBudget();
    if (epoch != m_backend->GetGraphicsQueueEpoch()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics epoch changed during memory budget refresh");
    }
    sample.OwnerId = m_ownerId;
    sample.QueueEpoch = epoch;

    const std::shared_ptr<const MemoryBudgetSnapshot> previous = GetMemoryBudgetSnapshot();
    const MemoryBudgetSnapshot empty;
    const MemoryBudgetSnapshot& history = previous && previous->QueueEpoch == epoch ? *previous : empty;
    const MemoryBudgetSnapshot& heapHistory =
            m_lastMemoryBudgetWithHeaps && m_lastMemoryBudgetWithHeaps->QueueEpoch == epoch
                    ? *m_lastMemoryBudgetWithHeaps
                    : empty;
    for (std::size_t index = 0; index < sample.Heaps.size(); ++index) {
        MemoryHeapBudget& heap = sample.Heaps[index];
        const MemoryHeapBudget prior = index < heapHistory.Heaps.size() ? heapHistory.Heaps[index] : MemoryHeapBudget{};
        UpdateHighWater(heap.Used, prior.Used);
        UpdateHighWater(heap.Reserved, prior.Reserved);
    }
    UpdateHighWater(sample.StagingPending, history.StagingPending);
    UpdateHighWater(sample.RetiredAwaitingCompletion, history.RetiredAwaitingCompletion);
    UpdateHighWater(sample.Transient, history.Transient);
    UpdateHighWater(sample.Persistent, history.Persistent);
    std::shared_ptr<const MemoryBudgetSnapshot> snapshot =
            std::make_shared<const MemoryBudgetSnapshot>(std::move(sample));
    if (!snapshot->Heaps.empty()) {
        m_lastMemoryBudgetWithHeaps = snapshot;
    } else if (m_lastMemoryBudgetWithHeaps && m_lastMemoryBudgetWithHeaps->QueueEpoch != epoch) {
        m_lastMemoryBudgetWithHeaps.reset();
    }
#if defined(__cpp_lib_atomic_shared_ptr)
    m_memoryBudget.store(std::move(snapshot), std::memory_order_release);
#else
    std::atomic_store_explicit(&m_memoryBudget, std::move(snapshot), std::memory_order_release);
#endif
}

std::shared_ptr<const MemoryBudgetSnapshot> Graphics::GetMemoryBudgetSnapshot() const noexcept {
#if defined(__cpp_lib_atomic_shared_ptr)
    return m_memoryBudget.load(std::memory_order_acquire);
#else
    return std::atomic_load_explicit(&m_memoryBudget, std::memory_order_acquire);
#endif
}

CompletionPoint Graphics::SubmitFrame(FrameSubmission submission) {
    if (submission.RequiresPresentation && !m_capabilities.Presentation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Graphics backend does not support presentation");
    }

    if (submission.FrameSlotIndex >= m_capabilities.MaxFramesInFlight) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Frame submission slot {} is out of range [0, {})",
                              submission.FrameSlotIndex,
                              m_capabilities.MaxFramesInFlight);
    }

    const std::uint64_t value = m_backend->SubmitFrame(std::move(submission));

    if (value == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned invalid completion value");
    }

    return NBackend::CompletionAccess::Make(m_ownerId, value, 1, m_backend->GetGraphicsQueueEpoch());
}

FrameSubmissionResult Graphics::TrySubmitFrame(FrameSubmission submission) {
    if (submission.FrameSlotIndex >= m_capabilities.MaxFramesInFlight ||
        (submission.RequiresPresentation && !m_capabilities.Presentation)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid presentation frame submission");
    }
    const auto result = m_backend->TrySubmitFrame(std::move(submission));
    return {
            .Status = result.Status,
            .Completion = result.CompletionValue == 0
                                ? CompletionPoint{}
                                : NBackend::CompletionAccess::Make(m_ownerId,
                                                                   result.CompletionValue,
                                                                   1,
                                                                   m_backend->GetGraphicsQueueEpoch()),
            .Failure = result.Failure,
    };
}

FrameSubmissionSetResult Graphics::TrySubmitFrameSet(FrameSubmission submission) {
    if (submission.FrameSlotIndex >= m_capabilities.MaxFramesInFlight ||
        (submission.RequiresPresentation && !m_capabilities.Presentation)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid presentation frame submission");
    }
    return m_backend->TrySubmitFrameSet(std::move(submission), m_ownerId);
}

ECompletionStatus Graphics::GetCompletionStatus(const CompletionSet& completion) const {
    return NBackend::CompletionAccess::GetStatus(completion, m_ownerId, [this](CompletionPoint point) {
        return m_backend->GetCompletionStatus(point);
    });
}

FrameSubmissionSetResult NBackend::IGraphicsBackend::TrySubmitFrameSet(FrameSubmission submission,
                                                                       std::uint64_t owner) {
    const BackendFrameResult result = TrySubmitFrame(std::move(submission));
    return {
            .Status = result.Status,
            .Completion =
                    CompletionSet{CompletionAccess::Make(owner, result.CompletionValue, 1, GetGraphicsQueueEpoch())},
            .Failure = result.Failure,
    };
}

ECompletionStatus NBackend::IGraphicsBackend::GetCompletionStatus(CompletionPoint point) const {
    CompletionAccess::ValidateDefaultQueue(point);
    return IsCompleted(point.GetValue()) ? ECompletionStatus::SUCCEEDED : ECompletionStatus::PENDING;
}

ESubmissionDrainStatus NBackend::CompletionAccess::Drain(Graphics& graphics, const CompletionSet& completion) {
    ValidateOwner(completion, graphics.m_ownerId);
    return graphics.m_backend->DrainSubmissions(completion);
}

void Graphics::SetPresentationSize(int width, int height) {
    m_backend->SetPresentationSize(width, height);
}

bool Graphics::IsCompleted(CompletionPoint completion) const {
    ValidateCompletionOwner(completion);
    return m_backend->IsCompleted(completion.m_value);
}

ReadbackOperation
Graphics::ReadBuffer(BufferHandle buffer, BufferReadbackRange range, NCommon::ResourceUseRecord resourceUse) {
    return m_backend->ReadBuffer(*this, buffer, range, std::move(resourceUse));
}

ReadbackOperation
Graphics::ReadImage(ImageHandle image, ImageReadbackSubresource subresource, NCommon::ResourceUseRecord resourceUse) {
    return m_backend->ReadImage(*this, image, subresource, std::move(resourceUse));
}

void Graphics::PollReadbacks() {
    m_backend->PollReadbacks();
}

ReadbackOperation NBackend::IGraphicsBackend::ReadBuffer(const Graphics&,
                                                         BufferHandle,
                                                         BufferReadbackRange,
                                                         NCommon::ResourceUseRecord&&) {
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Buffer readback is unavailable on this graphics backend");
}

ReadbackOperation NBackend::IGraphicsBackend::ReadImage(const Graphics&,
                                                        ImageHandle,
                                                        ImageReadbackSubresource,
                                                        NCommon::ResourceUseRecord&&) {
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Image readback is unavailable on this graphics backend");
}

void NBackend::IGraphicsBackend::PollReadbacks() {
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "GPU readback is unavailable on this graphics backend");
}

CompletionPoint Graphics::UploadImages(std::span<const ImageUpload> uploads) {
    m_backend->CheckResourceOwner();
    if (uploads.empty() || uploads.size() > NBackend::MAX_IMAGE_UPLOADS_PER_BATCH) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid image upload batch count");
    }
    if (m_backend->GetCapabilities().DeviceEpoch != m_capabilities.DeviceEpoch) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Image upload device epoch is stale");
    }
    const std::uint64_t queueEpoch = m_backend->GetGraphicsQueueEpoch();
    std::vector<NBackend::ImageUploadCopy> copies;
    copies.reserve(uploads.size());
    for (const ImageUpload& upload: uploads) {
        const ImageDescriptor& descriptor = ResolveImage(upload.Destination).Descriptor;
        const NBackend::ImageUploadLayout layout =
                NBackend::ValidateImageUploadLayout(descriptor, upload.Region, upload.Bytes.size());
        NBackend::ValidateImageUploadUsage(descriptor, EImageUploadUsage::TRANSFER_DESTINATION, false);
        NBackend::ValidateImageUploadUsage(descriptor, upload.InitialUsage, true);
        NBackend::ValidateImageUploadUsage(descriptor, upload.FinalUsage, false);
        NBackend::ImageUploadCopy copy{.Upload = &upload, .Layout = layout};
        for (NBackend::ImageUploadCopy& previous: copies) {
            if (previous.Upload->Destination == upload.Destination &&
                NBackend::IsSameImageSubresource(previous.Upload->Region, upload.Region)) {
                NBackend::ValidateImageUploadPair(*previous.Upload, upload);
                previous.IsLastInSubresource = false;
                copy.IsFirstInSubresource = false;
            }
        }
        copies.push_back(copy);
    }
    const std::uint64_t value = m_backend->UploadImages(copies);
    return NBackend::CompletionAccess::Make(m_ownerId, value, 1, queueEpoch);
}

void Graphics::PollUploads() {
    m_backend->CheckResourceOwner();
    m_backend->PollUploads();
}

std::uint64_t NBackend::IGraphicsBackend::UploadImages(std::span<const ImageUploadCopy>) {
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Image upload is unavailable on this graphics backend");
}

void NBackend::IGraphicsBackend::PollUploads() {
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Image upload is unavailable on this graphics backend");
}

BufferHandle Graphics::CreateBuffer(const BufferDescriptor& descriptor) {
    m_backend->CheckResourceOwner();
    if (descriptor.SizeBytes == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer size must be greater than zero");
    }

    if (descriptor.Usage == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer usage must not be empty");
    }

    if ((descriptor.Usage & ~KNOWN_BUFFER_USAGE_MASK) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer usage contains unknown flags");
    }

    if (descriptor.Access == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer access must not be empty");
    }

    if ((descriptor.Access & ~KNOWN_BUFFER_ACCESS_MASK) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer access contains unknown flags");
    }

    if (((descriptor.Usage & BufferUsage(EBufferUsage::StorageRead)) != 0 &&
         (descriptor.Access & BufferAccess(EBufferAccess::GpuRead)) == 0) ||
        ((descriptor.Usage & BufferUsage(EBufferUsage::StorageWrite)) != 0 &&
         (descriptor.Access & BufferAccess(EBufferAccess::GpuWrite)) == 0)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Storage buffer usage requires matching GPU access");
    }

    if (m_nextBufferGeneration == std::numeric_limits<std::uint64_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::OUT_OF_MEMORY, "Buffer generation space is exhausted");
    }

    const std::uint64_t value = m_backend->CreateBuffer(descriptor);

    if (value == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned invalid buffer handle");
    }

    BackendObjectCreationGuard creationGuard{
            *m_backend,
            value,
            &NBackend::IGraphicsBackend::DestroyBuffer,
    };

    const std::uint64_t generation = m_nextBufferGeneration;
    const auto [it, inserted] = m_buffers.emplace(value,
                                                  BufferRecord{
                                                          .Descriptor = descriptor,
                                                          .Generation = generation,
                                                  });

    if (!inserted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned duplicate buffer handle");
    }

    ++m_nextBufferGeneration;
    creationGuard.Release();

    return BufferHandle{m_ownerId, value, it->second.Generation};
}

void Graphics::DestroyBuffer(BufferHandle buffer, CompletionPoint completedAfter) {
    m_backend->CheckResourceOwner();
    const BufferRecord& record = ResolveBuffer(buffer);
    (void)record;

    std::optional<std::uint64_t> completedAfterValue;

    if (completedAfter.IsValid()) {
        ValidateCompletionOwner(completedAfter);
        completedAfterValue = completedAfter.m_value;
    }

    m_backend->DestroyBuffer(buffer.m_value, completedAfterValue);
    m_buffers.erase(buffer.m_value);
}

BufferDescriptor Graphics::GetBufferDescriptor(BufferHandle buffer) const {
    return ResolveBuffer(buffer).Descriptor;
}

GraphicsPipelineHandle Graphics::CreateGraphicsPipeline(const GraphicsPipelineDescriptor& descriptor) {
    ValidateGraphicsPipelineDescriptor(descriptor);

    if (m_nextGraphicsPipelineGeneration == std::numeric_limits<std::uint64_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::OUT_OF_MEMORY, "Graphics pipeline generation space is exhausted");
    }

    const std::uint64_t value = m_backend->CreateGraphicsPipeline(descriptor);

    if (value == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned invalid pipeline handle");
    }

    if (m_graphicsPipelines.contains(value)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned duplicate pipeline handle");
    }

    BackendObjectCreationGuard creationGuard{
            *m_backend,
            value,
            &NBackend::IGraphicsBackend::DestroyGraphicsPipeline,
    };

    const std::uint64_t generation = m_nextGraphicsPipelineGeneration;
    const auto [it, inserted] = m_graphicsPipelines.emplace(value,
                                                            GraphicsPipelineRecord{
                                                                    .Descriptor = descriptor,
                                                                    .Generation = generation,
                                                            });

    if (!inserted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned duplicate pipeline handle");
    }

    ++m_nextGraphicsPipelineGeneration;
    creationGuard.Release();

    return GraphicsPipelineHandle{m_ownerId, value, it->second.Generation};
}

void Graphics::DestroyGraphicsPipeline(GraphicsPipelineHandle pipeline, CompletionPoint completedAfter) {
    const GraphicsPipelineRecord& record = ResolveGraphicsPipeline(pipeline);
    (void)record;

    std::optional<std::uint64_t> completedAfterValue;

    if (completedAfter.IsValid()) {
        ValidateCompletionOwner(completedAfter);
        completedAfterValue = completedAfter.m_value;
    }

    m_backend->DestroyGraphicsPipeline(pipeline.m_value, completedAfterValue);
    m_graphicsPipelines.erase(pipeline.m_value);
}

GraphicsPipelineDescriptor Graphics::GetGraphicsPipelineDescriptor(GraphicsPipelineHandle pipeline) const {
    return ResolveGraphicsPipeline(pipeline).Descriptor;
}

ImageHandle Graphics::CreateImage(const ImageDescriptor& descriptor) {
    m_backend->CheckResourceOwner();
    if (descriptor.Extent.Width == 0 || descriptor.Extent.Height == 0 || descriptor.Extent.Depth == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image extent must be greater than zero");
    }

    if (descriptor.Extent.Depth != 1) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Only 2D images are supported");
    }

    if (descriptor.MipLevels == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image mip level count must be greater than zero");
    }

    if (descriptor.MipLevels > CalculateMaxMipLevels(descriptor.Extent)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image mip level count exceeds full mip chain");
    }

    if (descriptor.ArrayLayers == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image array layer count must be greater than zero");
    }

    if (descriptor.CubeCompatible && (descriptor.Extent.Width != descriptor.Extent.Height ||
                                      descriptor.ArrayLayers < 6 || descriptor.ArrayLayers % 6 != 0)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Cube images require square faces in groups of six");
    }

    if (descriptor.Usage == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image usage must not be empty");
    }

    if ((descriptor.Usage & ~KNOWN_IMAGE_USAGE_MASK) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image usage contains unknown flags");
    }

    if (descriptor.Access == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image access must not be empty");
    }

    if ((descriptor.Access & ~KNOWN_IMAGE_ACCESS_MASK) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image access contains unknown flags");
    }

    if (IsDepthFormat(descriptor.Format) && (descriptor.Usage & ImageUsage(EImageUsage::ColorAttachment)) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Depth image cannot use color attachment usage");
    }

    if (!IsDepthFormat(descriptor.Format) &&
        (descriptor.Usage & ImageUsage(EImageUsage::DepthStencilAttachment)) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Color image cannot use depth attachment usage");
    }

    if (((descriptor.Usage & ImageUsage(EImageUsage::StorageRead)) != 0 &&
         (descriptor.Access & ImageAccess(EImageAccess::GpuRead)) == 0) ||
        ((descriptor.Usage & ImageUsage(EImageUsage::StorageWrite)) != 0 &&
         (descriptor.Access & ImageAccess(EImageAccess::GpuWrite)) == 0)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Storage image usage requires matching GPU access");
    }

    if (m_nextImageGeneration == std::numeric_limits<std::uint64_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::OUT_OF_MEMORY, "Image generation space is exhausted");
    }

    const std::uint64_t value = m_backend->CreateImage(descriptor);

    if (value == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned invalid image handle");
    }

    BackendObjectCreationGuard creationGuard{
            *m_backend,
            value,
            &NBackend::IGraphicsBackend::DestroyImage,
    };

    const std::uint64_t generation = m_nextImageGeneration;
    const auto [it, inserted] = m_images.emplace(value,
                                                 ImageRecord{
                                                         .Descriptor = descriptor,
                                                         .Generation = generation,
                                                 });

    if (!inserted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned duplicate image handle");
    }

    ++m_nextImageGeneration;
    creationGuard.Release();

    return ImageHandle{m_ownerId, value, it->second.Generation};
}

void Graphics::DestroyImage(ImageHandle image, CompletionPoint completedAfter) {
    m_backend->CheckResourceOwner();
    const ImageRecord& record = ResolveImage(image);
    (void)record;

    for (const auto& [_, imageView]: m_imageViews) {
        if (imageView.Descriptor.Image == image) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Image still has live image views");
        }
    }

    std::optional<std::uint64_t> completedAfterValue;

    if (completedAfter.IsValid()) {
        ValidateCompletionOwner(completedAfter);
        completedAfterValue = completedAfter.m_value;
    }

    m_backend->DestroyImage(image.m_value, completedAfterValue);
    m_images.erase(image.m_value);
}

ImageDescriptor Graphics::GetImageDescriptor(ImageHandle image) const {
    return ResolveImage(image).Descriptor;
}

ImageViewHandle Graphics::CreateImageView(const ImageViewDescriptor& descriptor) {
    const ImageRecord& image = ResolveImage(descriptor.Image);

    if (descriptor.Aspects == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view aspect mask must not be empty");
    }

    if ((descriptor.Aspects & ~KNOWN_IMAGE_ASPECT_MASK) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view aspect mask contains unknown flags");
    }

    if (descriptor.Aspects != ExpectedImageAspect(image.Descriptor.Format)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Image view aspects are incompatible with image format");
    }

    if (descriptor.Format != image.Descriptor.Format) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view format must match image format");
    }

    if (descriptor.LevelCount == 0 || descriptor.BaseMipLevel >= image.Descriptor.MipLevels ||
        descriptor.LevelCount > image.Descriptor.MipLevels - descriptor.BaseMipLevel) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view mip range is invalid");
    }

    if (descriptor.LayerCount == 0 || descriptor.BaseArrayLayer >= image.Descriptor.ArrayLayers ||
        descriptor.LayerCount > image.Descriptor.ArrayLayers - descriptor.BaseArrayLayer) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view layer range is invalid");
    }

    if (descriptor.BaseArrayLayer != 0 || descriptor.LayerCount != 1) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Only single-layer 2D image views are supported");
    }

    if (m_nextImageViewGeneration == std::numeric_limits<std::uint64_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::OUT_OF_MEMORY, "Image view generation space is exhausted");
    }

    const std::uint64_t value = m_backend->CreateImageView(descriptor);

    if (value == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned invalid image view handle");
    }

    BackendObjectCreationGuard creationGuard{
            *m_backend,
            value,
            &NBackend::IGraphicsBackend::DestroyImageView,
    };

    const std::uint64_t generation = m_nextImageViewGeneration;
    const auto [it, inserted] = m_imageViews.emplace(value,
                                                     ImageViewRecord{
                                                             .Descriptor = descriptor,
                                                             .Generation = generation,
                                                     });

    if (!inserted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned duplicate image view handle");
    }

    ++m_nextImageViewGeneration;
    creationGuard.Release();

    return ImageViewHandle{m_ownerId, value, it->second.Generation};
}

void Graphics::DestroyImageView(ImageViewHandle imageView, CompletionPoint completedAfter) {
    const ImageViewRecord& record = ResolveImageView(imageView);
    (void)record;

    std::optional<std::uint64_t> completedAfterValue;

    if (completedAfter.IsValid()) {
        ValidateCompletionOwner(completedAfter);
        completedAfterValue = completedAfter.m_value;
    }

    m_backend->DestroyImageView(imageView.m_value, completedAfterValue);
    m_imageViews.erase(imageView.m_value);
}

ImageViewDescriptor Graphics::GetImageViewDescriptor(ImageViewHandle imageView) const {
    return ResolveImageView(imageView).Descriptor;
}

SamplerHandle Graphics::CreateSampler(const SamplerDescriptor& descriptor) {
    if (!std::isfinite(descriptor.MinLod) || !std::isfinite(descriptor.MaxLod) || descriptor.MinLod < 0.0F ||
        descriptor.MaxLod < descriptor.MinLod) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Sampler LOD range is invalid");
    }

    if (m_nextSamplerGeneration == std::numeric_limits<std::uint64_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::OUT_OF_MEMORY, "Sampler generation space is exhausted");
    }

    const std::uint64_t value = m_backend->CreateSampler(descriptor);

    if (value == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned invalid sampler handle");
    }

    BackendObjectCreationGuard creationGuard{
            *m_backend,
            value,
            &NBackend::IGraphicsBackend::DestroySampler,
    };

    const std::uint64_t generation = m_nextSamplerGeneration;
    const auto [it, inserted] = m_samplers.emplace(value,
                                                   SamplerRecord{
                                                           .Descriptor = descriptor,
                                                           .Generation = generation,
                                                   });

    if (!inserted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graphics backend returned duplicate sampler handle");
    }

    ++m_nextSamplerGeneration;
    creationGuard.Release();

    return SamplerHandle{m_ownerId, value, it->second.Generation};
}

void Graphics::DestroySampler(SamplerHandle sampler, CompletionPoint completedAfter) {
    const SamplerRecord& record = ResolveSampler(sampler);
    (void)record;

    std::optional<std::uint64_t> completedAfterValue;

    if (completedAfter.IsValid()) {
        ValidateCompletionOwner(completedAfter);
        completedAfterValue = completedAfter.m_value;
    }

    m_backend->DestroySampler(sampler.m_value, completedAfterValue);
    m_samplers.erase(sampler.m_value);
}

SamplerDescriptor Graphics::GetSamplerDescriptor(SamplerHandle sampler) const {
    return ResolveSampler(sampler).Descriptor;
}

NBackend::IGraphicsBackend& NBackend::ReadbackAccess::GetBackend(Graphics& graphics) noexcept {
    return *graphics.m_backend;
}

std::uint64_t NBackend::ReadbackAccess::ResolveBuffer(const Graphics& graphics,
                                                      const IGraphicsBackend& backend,
                                                      BufferHandle handle) {
    if (graphics.m_backend.get() != &backend) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer readback belongs to another Graphics backend");
    }
    (void)graphics.ResolveBuffer(handle);
    return handle.GetValue();
}

std::uint64_t
NBackend::ReadbackAccess::ResolveImage(const Graphics& graphics, const IGraphicsBackend& backend, ImageHandle handle) {
    if (graphics.m_backend.get() != &backend) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image readback belongs to another Graphics backend");
    }
    (void)graphics.ResolveImage(handle);
    return handle.GetValue();
}

const Graphics::BufferRecord& Graphics::ResolveBuffer(BufferHandle buffer) const {
    if (!buffer.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer handle is invalid");
    }

    if (buffer.m_ownerId != m_ownerId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer handle belongs to another Graphics");
    }

    const auto it = m_buffers.find(buffer.m_value);

    if (it == m_buffers.end() || it->second.Generation != buffer.m_generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Buffer handle is stale");
    }

    return it->second;
}

const Graphics::ImageRecord& Graphics::ResolveImage(ImageHandle image) const {
    if (!image.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image handle is invalid");
    }

    if (image.m_ownerId != m_ownerId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image handle belongs to another Graphics");
    }

    const auto it = m_images.find(image.m_value);

    if (it == m_images.end() || it->second.Generation != image.m_generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image handle is stale");
    }

    return it->second;
}

const Graphics::ImageViewRecord& Graphics::ResolveImageView(ImageViewHandle imageView) const {
    if (!imageView.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view handle is invalid");
    }

    if (imageView.m_ownerId != m_ownerId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view handle belongs to another Graphics");
    }

    const auto it = m_imageViews.find(imageView.m_value);

    if (it == m_imageViews.end() || it->second.Generation != imageView.m_generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image view handle is stale");
    }

    return it->second;
}

const Graphics::SamplerRecord& Graphics::ResolveSampler(SamplerHandle sampler) const {
    if (!sampler.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Sampler handle is invalid");
    }

    if (sampler.m_ownerId != m_ownerId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Sampler handle belongs to another Graphics");
    }

    const auto it = m_samplers.find(sampler.m_value);

    if (it == m_samplers.end() || it->second.Generation != sampler.m_generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Sampler handle is stale");
    }

    return it->second;
}

const Graphics::GraphicsPipelineRecord& Graphics::ResolveGraphicsPipeline(GraphicsPipelineHandle pipeline) const {
    if (!pipeline.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Graphics pipeline handle is invalid");
    }

    if (pipeline.m_ownerId != m_ownerId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "Graphics pipeline handle belongs to another Graphics");
    }

    const auto it = m_graphicsPipelines.find(pipeline.m_value);

    if (it == m_graphicsPipelines.end() || it->second.Generation != pipeline.m_generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Graphics pipeline handle is stale");
    }

    return it->second;
}

void Graphics::ValidateCompletionOwner(CompletionPoint completion) const {
    if (!completion.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Completion point is invalid");
    }

    if (completion.m_ownerId != m_ownerId || completion.m_queueId != 1 ||
        completion.m_queueEpoch != m_backend->GetGraphicsQueueEpoch()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Completion point belongs to another Graphics");
    }
}

std::uint64_t Graphics::AcquireOwnerId() {
    static std::atomic<std::uint64_t> nextOwnerId{1};

    std::uint64_t current = nextOwnerId.load(std::memory_order_relaxed);

    do {
        if (current == std::numeric_limits<std::uint64_t>::max()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::OUT_OF_MEMORY, "Graphics owner id space is exhausted");
        }
    } while (!nextOwnerId.compare_exchange_weak(current,
                                                current + 1,
                                                std::memory_order_relaxed,
                                                std::memory_order_relaxed));

    return current;
}

bool SatisfiesRequirements(const GraphicsCapabilities& capabilities,
                           const RequiredGraphicsCapabilities& requirements) noexcept {
    const RequiredGraphicsCapabilities profile = MakeRequiredGraphicsCapabilities(requirements.Profile);
    if ((requirements.Presentation || profile.Presentation) && !capabilities.Presentation) {
        return false;
    }

    if ((requirements.TimelineCompletion || profile.TimelineCompletion) && !capabilities.TimelineCompletion) {
        return false;
    }

    if (capabilities.MaxFramesInFlight < std::max(requirements.MaxFramesInFlight, profile.MaxFramesInFlight))
        return false;
    if (capabilities.Formats.MaxColorAttachmentSamples <
        std::max(requirements.MinColorAttachmentSamples, profile.MinColorAttachmentSamples))
        return false;
    if (capabilities.Formats.MaxDepthStencilAttachmentSamples <
        std::max(requirements.MinDepthStencilAttachmentSamples, profile.MinDepthStencilAttachmentSamples))
        return false;
    if (capabilities.ShaderCompute.MaxComputeWorkGroupInvocations <
        std::max(requirements.MinComputeWorkGroupInvocations, profile.MinComputeWorkGroupInvocations))
        return false;
    if (capabilities.DrawIndirect.MaxDrawIndirectCount <
        std::max(requirements.MinDrawIndirectCount, profile.MinDrawIndirectCount))
        return false;
    if (capabilities.Bindings.MaxBoundDescriptorSets <
        std::max(requirements.MinBoundDescriptorSets, profile.MinBoundDescriptorSets))
        return false;
    if (capabilities.Bindings.MaxPerStageStorageBuffers <
        std::max(requirements.MinPerStageStorageBuffers, profile.MinPerStageStorageBuffers))
        return false;
    if (capabilities.Memory.DeviceLocalMemoryBytes <
        std::max(requirements.MinDeviceLocalMemoryBytes, profile.MinDeviceLocalMemoryBytes))
        return false;

    if ((requirements.Compute || profile.Compute) && !capabilities.ShaderCompute.Compute)
        return false;
    if ((requirements.DrawIndirect || profile.DrawIndirect) && !capabilities.DrawIndirect.DrawIndirect)
        return false;
    if ((requirements.DrawIndirectCount || profile.DrawIndirectCount) && !capabilities.DrawIndirect.DrawIndirectCount)
        return false;
    if ((requirements.StorageBuffers || profile.StorageBuffers) && !capabilities.Bindings.StorageBuffers)
        return false;
    if ((requirements.DescriptorIndexing || profile.DescriptorIndexing) && !capabilities.Bindings.DescriptorIndexing)
        return false;
    if ((requirements.TimestampQueries || profile.TimestampQueries) && !capabilities.Profiling.TimestampQueries)
        return false;
    return true;
}

RequiredGraphicsCapabilities MakeRequiredGraphicsCapabilities(EGraphicsCapabilityProfile profile) noexcept {
    switch (profile) {
    case EGraphicsCapabilityProfile::BASE:
        return {.Presentation = false};
    case EGraphicsCapabilityProfile::ADVANCED:
        return {.Presentation = false,
                .Profile = EGraphicsCapabilityProfile::BASE,
                .Compute = true,
                .DrawIndirect = true,
                .StorageBuffers = true,
                .MinComputeWorkGroupInvocations = 128,
                .MinBoundDescriptorSets = 4};
    case EGraphicsCapabilityProfile::HIGH_END:
        return {.Presentation = false,
                .Profile = EGraphicsCapabilityProfile::BASE,
                .Compute = true,
                .DrawIndirect = true,
                .DrawIndirectCount = true,
                .StorageBuffers = true,
                .DescriptorIndexing = true,
                .TimestampQueries = true,
                .MinColorAttachmentSamples = 4,
                .MinDepthStencilAttachmentSamples = 4,
                .MinComputeWorkGroupInvocations = 256,
                .MinDrawIndirectCount = 1,
                .MinBoundDescriptorSets = 4,
                .MinPerStageStorageBuffers = 4};
    }
    return {};
}

} // namespace NGraphics

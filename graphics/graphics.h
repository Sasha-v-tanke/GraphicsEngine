#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <unordered_map>

#include <GraphicsEngine/graphics/buffer.h>
#include <GraphicsEngine/graphics/completion_point.h>
#include <GraphicsEngine/graphics/completion_set.h>
#include <GraphicsEngine/graphics/frame_submission.h>
#include <GraphicsEngine/graphics/graphics_capabilities.h>
#include <GraphicsEngine/graphics/graphics_config.h>
#include <GraphicsEngine/graphics/graphics_pipeline.h>
#include <GraphicsEngine/graphics/image.h>
#include <GraphicsEngine/graphics/memory_budget.h>
#include <GraphicsEngine/graphics/readback.h>
#include <GraphicsEngine/graphics/upload.h>
#include <GraphicsEngine/lib/common/resource_use_record.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NGraphics {

class Graphics;

namespace NBackend {

class IGraphicsBackend;
class ReadbackAccess;
[[nodiscard]] Graphics CreateGraphicsForBackend(std::unique_ptr<IGraphicsBackend> backend,
                                                const RequiredGraphicsCapabilities& requiredCapabilities);

} // namespace NBackend

class Graphics final: public NCommon::NonTransferable {
public:
    explicit Graphics(const GraphicsConfig& config = {});
    ~Graphics();

    [[nodiscard]] const GraphicsCapabilities& GetCapabilities() const noexcept;

    // Owner thread only. Samples without progressing or waiting for submitted work.
    // Failure leaves the previous snapshot published.
    void RefreshMemoryBudget();
    // Concurrent observers get an immutable sample that can outlive Graphics.
    // Returns nullptr until the first successful refresh.
    [[nodiscard]] std::shared_ptr<const MemoryBudgetSnapshot> GetMemoryBudgetSnapshot() const noexcept;

    [[nodiscard]] CompletionPoint SubmitFrame(FrameSubmission submission);
    // Nonblocking acquire; retries retain the same frame identity. Inspect Completion before Failure.
    [[nodiscard]] FrameSubmissionResult TrySubmitFrame(FrameSubmission submission);
    [[nodiscard]] FrameSubmissionSetResult TrySubmitFrameSet(FrameSubmission submission);
    // Invalid or stale points are rejected. Backend query errors can be retried.
    [[nodiscard]] ECompletionStatus GetCompletionStatus(const CompletionSet& completion) const;
    void SetPresentationSize(int width, int height);
    [[nodiscard]] bool IsCompleted(CompletionPoint completion) const;

    // Initiate and collect on the graphics owner thread. Admission errors throw
    // NCommon::Exception (including UNSUPPORTED without a readback backend).
    [[nodiscard]] ReadbackOperation
    ReadBuffer(BufferHandle buffer, BufferReadbackRange range, NCommon::ResourceUseRecord resourceUse = {});
    [[nodiscard]] ReadbackOperation
    ReadImage(ImageHandle image, ImageReadbackSubresource subresource, NCommon::ResourceUseRecord resourceUse = {});
    // Nonblocking progress and retirement. Operation copies can be observed on workers.
    void PollReadbacks();

    // Owner thread. Copies source bytes before returning a completion for the whole batch.
    // Boxes sharing an aspect/mip/layer must be disjoint and agree on initial and final usage.
    // UNDEFINED requires an uninitialized subresource. Unwritten texels remain undefined.
    // Admission throws before submission on malformed input, unavailable GPU or staging exhaustion.
    [[nodiscard]] CompletionPoint UploadImages(std::span<const ImageUpload> uploads);
    // Nonblocking staging and destination retirement on the owner thread.
    void PollUploads();

    [[nodiscard]] BufferHandle CreateBuffer(const BufferDescriptor& descriptor);
    void DestroyBuffer(BufferHandle buffer, CompletionPoint completedAfter = {});
    [[nodiscard]] BufferDescriptor GetBufferDescriptor(BufferHandle buffer) const;
    [[nodiscard]] ImageHandle CreateImage(const ImageDescriptor& descriptor);
    void DestroyImage(ImageHandle image, CompletionPoint completedAfter = {});
    [[nodiscard]] ImageDescriptor GetImageDescriptor(ImageHandle image) const;
    [[nodiscard]] ImageViewHandle CreateImageView(const ImageViewDescriptor& descriptor);
    void DestroyImageView(ImageViewHandle imageView, CompletionPoint completedAfter = {});
    [[nodiscard]] ImageViewDescriptor GetImageViewDescriptor(ImageViewHandle imageView) const;
    [[nodiscard]] SamplerHandle CreateSampler(const SamplerDescriptor& descriptor);
    void DestroySampler(SamplerHandle sampler, CompletionPoint completedAfter = {});
    [[nodiscard]] SamplerDescriptor GetSamplerDescriptor(SamplerHandle sampler) const;

    [[nodiscard]] GraphicsPipelineHandle CreateGraphicsPipeline(const GraphicsPipelineDescriptor& descriptor);
    void DestroyGraphicsPipeline(GraphicsPipelineHandle pipeline, CompletionPoint completedAfter = {});
    [[nodiscard]] GraphicsPipelineDescriptor GetGraphicsPipelineDescriptor(GraphicsPipelineHandle pipeline) const;

private:
    explicit Graphics(std::unique_ptr<NBackend::IGraphicsBackend> backend,
                      const RequiredGraphicsCapabilities& requiredCapabilities = {});

    friend class NBackend::CompletionAccess;
    friend class NBackend::ReadbackAccess;
    [[nodiscard]] static std::uint64_t AcquireOwnerId();

    struct BufferRecord {
        BufferDescriptor Descriptor;
        std::uint64_t Generation = 0;
    };

    struct GraphicsPipelineRecord {
        GraphicsPipelineDescriptor Descriptor;
        std::uint64_t Generation = 0;
    };

    struct ImageRecord {
        ImageDescriptor Descriptor;
        std::uint64_t Generation = 0;
    };

    struct ImageViewRecord {
        ImageViewDescriptor Descriptor;
        std::uint64_t Generation = 0;
    };

    struct SamplerRecord {
        SamplerDescriptor Descriptor;
        std::uint64_t Generation = 0;
    };

    [[nodiscard]] const BufferRecord& ResolveBuffer(BufferHandle buffer) const;
    [[nodiscard]] const ImageRecord& ResolveImage(ImageHandle image) const;
    [[nodiscard]] const ImageViewRecord& ResolveImageView(ImageViewHandle imageView) const;
    [[nodiscard]] const SamplerRecord& ResolveSampler(SamplerHandle sampler) const;
    [[nodiscard]] const GraphicsPipelineRecord& ResolveGraphicsPipeline(GraphicsPipelineHandle pipeline) const;
    void ValidateCompletionOwner(CompletionPoint completion) const;

    friend Graphics NBackend::CreateGraphicsForBackend(std::unique_ptr<NBackend::IGraphicsBackend> backend,
                                                       const RequiredGraphicsCapabilities& requiredCapabilities);

private:
    std::unique_ptr<NBackend::IGraphicsBackend> m_backend;
    GraphicsCapabilities m_capabilities;
    const std::uint64_t m_ownerId;
    const std::thread::id m_ownerThread = std::this_thread::get_id();
#if defined(__cpp_lib_atomic_shared_ptr)
    std::atomic<std::shared_ptr<const MemoryBudgetSnapshot>> m_memoryBudget;
#else
    // Some C++23 libraries only provide the shared_ptr atomic free functions.
    std::shared_ptr<const MemoryBudgetSnapshot> m_memoryBudget;
#endif
    std::shared_ptr<const MemoryBudgetSnapshot> m_lastMemoryBudgetWithHeaps;
    bool m_refreshingMemoryBudget = false;
    std::uint64_t m_nextBufferGeneration = 1;
    std::uint64_t m_nextGraphicsPipelineGeneration = 1;
    std::unordered_map<std::uint64_t, GraphicsPipelineRecord> m_graphicsPipelines;
    std::uint64_t m_nextImageGeneration = 1;
    std::uint64_t m_nextImageViewGeneration = 1;
    std::uint64_t m_nextSamplerGeneration = 1;
    std::unordered_map<std::uint64_t, BufferRecord> m_buffers;
    std::unordered_map<std::uint64_t, ImageRecord> m_images;
    std::unordered_map<std::uint64_t, ImageViewRecord> m_imageViews;
    std::unordered_map<std::uint64_t, SamplerRecord> m_samplers;
};

} // namespace NGraphics

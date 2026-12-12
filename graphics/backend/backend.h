#pragma once

#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <utility>

#include <graphics/backend/image_upload_layout.h>
#include <graphics/buffer.h>
#include <graphics/frame_submission.h>
#include <graphics/graphics_capabilities.h>
#include <graphics/graphics_pipeline.h>
#include <graphics/image.h>
#include <graphics/memory_budget.h>
#include <graphics/readback.h>
#include <lib/common/resource_use_record.h>
#include <lib/common/wrapper/non_transferable.h>

namespace NGraphics {
class Graphics;
}

namespace NGraphics::NBackend {

struct BackendFrameResult {
    EFrameSubmissionStatus Status = EFrameSubmissionStatus::NOT_READY;
    std::uint64_t CompletionValue = 0;
    std::exception_ptr Failure = {};
};

struct ImageUploadCopy {
    const ImageUpload* Upload = nullptr;
    ImageUploadLayout Layout;
    bool IsFirstInSubresource = true;
    bool IsLastInSubresource = true;
};

class IGraphicsBackend: public NCommon::NonTransferable {
public:
    virtual ~IGraphicsBackend() = default;

    [[nodiscard]] virtual const GraphicsCapabilities& GetCapabilities() const noexcept = 0;
    // Called on the Graphics owner thread. Return current counters without progressing GPU work.
    [[nodiscard]] virtual MemoryBudgetSnapshot SampleMemoryBudget() const {
        return {};
    }

    [[nodiscard]] virtual std::uint64_t SubmitFrame(FrameSubmission submission) = 0;
    [[nodiscard]] virtual BackendFrameResult TrySubmitFrame(FrameSubmission submission) {
        return {.Status = EFrameSubmissionStatus::PRESENTED, .CompletionValue = SubmitFrame(std::move(submission))};
    }
    // Prepare completion and use storage before native submission. After accepting
    // work, return every accepted point even if later submission or presentation fails.
    [[nodiscard]] virtual FrameSubmissionSetResult TrySubmitFrameSet(FrameSubmission submission, std::uint64_t owner);
    [[nodiscard]] virtual ECompletionStatus GetCompletionStatus(CompletionPoint point) const;
    // A definitive result proves safe retirement of every point in this set.
    [[nodiscard]] virtual ESubmissionDrainStatus DrainSubmissions(const CompletionSet&) {
        return ESubmissionDrainStatus::UNCONFIRMED;
    }
    virtual void SetPresentationSize(int, int) {
    }
    [[nodiscard]] virtual bool IsCompleted(std::uint64_t completionValue) const = 0;
    [[nodiscard]] virtual ReadbackOperation ReadBuffer(const Graphics& graphics,
                                                       BufferHandle buffer,
                                                       BufferReadbackRange range,
                                                       NCommon::ResourceUseRecord&& resourceUse);
    [[nodiscard]] virtual ReadbackOperation ReadImage(const Graphics& graphics,
                                                      ImageHandle image,
                                                      ImageReadbackSubresource subresource,
                                                      NCommon::ResourceUseRecord&& resourceUse);
    virtual void PollReadbacks();

    [[nodiscard]] virtual std::uint64_t GetGraphicsQueueEpoch() const noexcept {
        return 1;
    }
    [[nodiscard]] virtual std::uint64_t UploadImages(std::span<const ImageUploadCopy> copies);
    virtual void PollUploads();

    virtual void CheckResourceOwner() const {
    }

    [[nodiscard]] virtual std::uint64_t CreateBuffer(const BufferDescriptor& descriptor) = 0;
    virtual void DestroyBuffer(std::uint64_t bufferValue, std::optional<std::uint64_t> completedAfter) noexcept = 0;
    [[nodiscard]] virtual std::uint64_t CreateGraphicsPipeline(const GraphicsPipelineDescriptor& descriptor) = 0;
    virtual void DestroyGraphicsPipeline(std::uint64_t pipelineValue,
                                         std::optional<std::uint64_t> completedAfter) noexcept = 0;
    [[nodiscard]] virtual std::uint64_t CreateImage(const ImageDescriptor& descriptor) = 0;
    virtual void DestroyImage(std::uint64_t imageValue, std::optional<std::uint64_t> completedAfter) noexcept = 0;
    [[nodiscard]] virtual std::uint64_t CreateImageView(const ImageViewDescriptor& descriptor) = 0;
    virtual void DestroyImageView(std::uint64_t imageViewValue,
                                  std::optional<std::uint64_t> completedAfter) noexcept = 0;
    [[nodiscard]] virtual std::uint64_t CreateSampler(const SamplerDescriptor& descriptor) = 0;
    virtual void DestroySampler(std::uint64_t samplerValue, std::optional<std::uint64_t> completedAfter) noexcept = 0;
};

} // namespace NGraphics::NBackend

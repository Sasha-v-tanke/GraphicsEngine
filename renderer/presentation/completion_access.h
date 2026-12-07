#pragma once

#include <graphics/completion_set.h>
#include <graphics/frame_submission.h>
#include <renderer/presentation/presentation.h>

namespace NRenderer::NInternal {

// Owner-thread bridge for Application's internal presentation runtime.
class GraphCompletionAccess final {
public:
    [[nodiscard]] static NGraphics::FrameSubmissionSetResult
    Render(GraphPresentation& presentation, RenderFrameIdentity frame, const GraphPresentation::BuildGraph& build) {
        return presentation.RenderWithCompletion(frame, build);
    }

    [[nodiscard]] static NGraphics::ECompletionStatus GetStatus(const GraphPresentation& presentation,
                                                                const NGraphics::CompletionSet& completion) {
        return presentation.GetCompletionStatus(completion);
    }

    [[nodiscard]] static NGraphics::ESubmissionDrainStatus Drain(GraphPresentation& presentation,
                                                                 const NGraphics::CompletionSet& completion) {
        return presentation.DrainSubmissions(completion);
    }
};

} // namespace NRenderer::NInternal

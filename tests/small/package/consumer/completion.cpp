#include <cstdlib>
#include <span>

#include <GraphicsEngine/graphics/completion_set.h>
#include <GraphicsEngine/graphics/graphics.h>

int main() {
    const NGraphics::CompletionSet empty{std::span<const NGraphics::CompletionPoint>{}};
    const NGraphics::FrameSubmissionSetResult retry{.Status = NGraphics::EFrameSubmissionStatus::NOT_READY,
                                                    .Completion = empty};
    const NGraphics::FrameSubmissionResult legacy;
    const NGraphics::CompletionSet legacySet{legacy.Completion};
    return retry.Completion.GetPoints().empty() && legacySet.GetPoints().empty() ? EXIT_SUCCESS : EXIT_FAILURE;
}

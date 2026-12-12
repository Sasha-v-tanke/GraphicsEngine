#pragma once

#include <functional>

#include <GraphicsEngine/renderer/render_graph.h>

namespace NRenderer::NInternal {

struct GraphAttachmentFormats {
    NGraphics::EPixelFormat Color = NGraphics::EPixelFormat::UNDEFINED;
    NGraphics::EPixelFormat Depth = NGraphics::EPixelFormat::UNDEFINED;
    NGraphics::ESampleCount Samples = NGraphics::ESampleCount::X1;

    friend bool operator==(const GraphAttachmentFormats&, const GraphAttachmentFormats&) = default;
};

[[nodiscard]] bool MatchesAttachments(const NGraphics::GraphicsPipelineDescriptor& pipeline,
                                      const GraphAttachmentFormats& formats);

// Validates the supported serial color subset before native recording. Resolver
// verifies exact prepared asset versions and returns their immutable pipeline data.
void ValidateColorExecution(
        const CompiledGraph& graph,
        RenderFrameIdentity frame,
        const std::shared_ptr<const SwapchainGraphTarget>& target,
        const std::function<const NGraphics::GraphicsPipelineDescriptor&(const DrawCommandData&)>& resolve);
// A null pipeline denotes a diagnosed skip. The draw and graph are still validated.
void ValidatePreparedExecution(
        const CompiledGraph& graph,
        RenderFrameIdentity frame,
        const std::shared_ptr<const SwapchainGraphTarget>& target,
        const std::function<const NGraphics::GraphicsPipelineDescriptor*(const DrawCommandData&,
                                                                         const GraphAttachmentFormats&)>& resolve,
        bool allowDepth);
} // namespace NRenderer::NInternal

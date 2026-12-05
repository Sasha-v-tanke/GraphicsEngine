#include "execution_validation.h"

#include <cmath>
#include <string_view>

#include <lib/common/error/exception.h>
#include <math/transform.h>

namespace NRenderer::NInternal {

bool MatchesAttachments(const NGraphics::GraphicsPipelineDescriptor& pipeline, const GraphAttachmentFormats& formats) {
    return pipeline.ColorAttachmentFormats.size() == 1 && pipeline.ColorAttachmentFormats[0] == formats.Color &&
           pipeline.Samples == formats.Samples && pipeline.DepthAttachmentFormat == formats.Depth &&
           (formats.Depth != NGraphics::EPixelFormat::UNDEFINED ||
            (!pipeline.DepthState.TestEnabled && !pipeline.DepthState.WriteEnabled));
}

void ValidateColorExecution(
        const CompiledGraph& graph,
        RenderFrameIdentity frame,
        const std::shared_ptr<const SwapchainGraphTarget>& target,
        const std::function<const NGraphics::GraphicsPipelineDescriptor&(const DrawCommandData&)>& resolve) {
    if (!resolve) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Graph requires a pipeline resolver");
    }
    ValidatePreparedExecution(
            graph,
            frame,
            target,
            [&](const DrawCommandData& draw, const GraphAttachmentFormats&) { return &resolve(draw); },
            false);
}

void ValidatePreparedExecution(
        const CompiledGraph& graph,
        RenderFrameIdentity frame,
        const std::shared_ptr<const SwapchainGraphTarget>& target,
        const std::function<const NGraphics::GraphicsPipelineDescriptor*(const DrawCommandData&,
                                                                         const GraphAttachmentFormats&)>& resolve,
        bool allowDepth) {
    graph.ValidateResources(frame);
    const auto invalid = [](std::string_view message) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "{}", message);
    };
    if (!target || !target->IsValid() || !resolve || graph.GetPasses().empty()) {
        invalid("Graph requires the current acquired target and executable passes");
    }
    std::size_t targets = 0;
    for (const ImportedGraphResource& resource: graph.GetResources()) {
        if (resource.Kind == EGraphResourceKind::SWAPCHAIN) {
            if (resource.Swapchain.lock() != target || resource.InitialUsage != EResourceUsage::UNDEFINED) {
                invalid("Graph must use exactly the acquired swapchain target in Undefined state");
            }
            ++targets;
        } else if (resource.Lifetime != EGraphResourceLifetime::TRANSIENT ||
                   resource.Kind != EGraphResourceKind::IMAGE ||
                   resource.ImageDescription.Samples != NGraphics::ESampleCount::X1 ||
                   (resource.ImageDescription.Format != NGraphics::EPixelFormat::RGBA8_UNORM &&
                    resource.ImageDescription.Format != NGraphics::EPixelFormat::BGRA8_UNORM &&
                    (!allowDepth || resource.ImageDescription.Format != NGraphics::EPixelFormat::D32_FLOAT))) {
            invalid("Unsupported transient attachment in graph execution");
        }
    }
    if (targets != 1) {
        invalid("Graph must import exactly the acquired target");
    }
    for (const auto& pass: graph.GetPasses()) {
        const auto& desc = pass.Description;
        if (desc.Writes.size() != (desc.DepthAttachment ? 2U : 1U) || desc.ColorAttachments.size() != 1 ||
            (desc.DepthAttachment && !allowDepth)) {
            invalid("Graph execution requires one color attachment and supports optional standard depth");
        }
        if (!desc.Reads.empty()) {
            invalid("Color executor does not bind graph resources to material inputs");
        }
        const GraphImageDescription& attachment = graph.GetResource(desc.ColorAttachments[0].Resource).ImageDescription;
        GraphAttachmentFormats formats{attachment.Format, NGraphics::EPixelFormat::UNDEFINED, attachment.Samples};
        if (desc.DepthAttachment) {
            const GraphImageDescription& depth = graph.GetResource(desc.DepthAttachment->Resource).ImageDescription;
            formats.Depth = depth.Format;
            if (formats.Depth != NGraphics::EPixelFormat::D32_FLOAT || depth.Extent.Width != attachment.Extent.Width ||
                depth.Extent.Height != attachment.Extent.Height || depth.Samples != formats.Samples) {
                invalid("Incompatible standard depth attachment");
            }
        }
        for (const auto& draw: desc.DrawCommands) {
            if (!draw.Mesh.IsValid() || !draw.Material.IsValid() || draw.MeshVersion == 0 ||
                draw.MaterialVersion == 0) {
                invalid("Invalid draw resource identity/version");
            }
            const auto matrix = draw.ViewProjection *
                                draw.ResolvedWorldTransform.value_or(NMath::ComposeTransform(draw.WorldTransform));
            for (float value: matrix.GetValues()) {
                if (!std::isfinite(value))
                    invalid("Nonfinite draw transform");
            }
            const NGraphics::GraphicsPipelineDescriptor* pipeline = resolve(draw, formats);
            if (pipeline && !MatchesAttachments(*pipeline, formats)) {
                invalid("Prepared draw pipeline is incompatible with the graph attachments");
            }
        }
    }
}
} // namespace NRenderer::NInternal

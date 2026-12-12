#include "standard_pipeline.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <lib/common/error/exception.h>
#include <renderer/presentation/standard_shader_words.h>

namespace NRenderer {
namespace {

struct StandardShader {
    const char* Key;
    NResources::EShaderStage Stage;
    std::span<const std::uint32_t> Words;
};

constexpr StandardShader VERTEX{"standard/opaque.vert", NResources::EShaderStage::VERTEX, NInternal::OPAQUE_VERTEX};
constexpr StandardShader FRAGMENT{"standard/opaque.frag",
                                  NResources::EShaderStage::FRAGMENT,
                                  NInternal::OPAQUE_FRAGMENT};
constexpr StandardShader TEXTURED_VERTEX{"standard/opaque_textured.vert",
                                         NResources::EShaderStage::VERTEX,
                                         NInternal::OPAQUE_TEXTURED_VERTEX};
constexpr StandardShader TEXTURED_FRAGMENT{"standard/opaque_textured.frag",
                                           NResources::EShaderStage::FRAGMENT,
                                           NInternal::OPAQUE_TEXTURED_FRAGMENT};

enum class EStandardPipeline {
    OPAQUE,
    OPAQUE_TEXTURED,
};

std::optional<EStandardPipeline> ResolvePipeline(const NResources::ResourceIdentity& identity) {
    if (identity.GetResourceClass() != "pipeline") {
        return std::nullopt;
    }
    if (identity.GetKey() == "standard/opaque") {
        return EStandardPipeline::OPAQUE;
    }
    if (identity.GetKey() == "standard/opaque_textured") {
        return EStandardPipeline::OPAQUE_TEXTURED;
    }
    return std::nullopt;
}

const StandardShader& GetVertex(EStandardPipeline pipeline) {
    return pipeline == EStandardPipeline::OPAQUE_TEXTURED ? TEXTURED_VERTEX : VERTEX;
}

const StandardShader& GetFragment(EStandardPipeline pipeline) {
    return pipeline == EStandardPipeline::OPAQUE_TEXTURED ? TEXTURED_FRAGMENT : FRAGMENT;
}

NResources::ResourceHandle<NResources::ShaderArtifact> Request(NResources::ResourceManager& resources,
                                                               const StandardShader& shader) {
    return resources.Request<NResources::ShaderArtifact>({"shader", shader.Key});
}

std::optional<NGraphics::GraphicsPipelineDescriptor> Describe(NResources::ResourceManager& resources,
                                                              const NResources::ResourceIdentity& identity,
                                                              NGraphics::EPixelFormat color,
                                                              NGraphics::EPixelFormat depth,
                                                              NGraphics::ESampleCount samples,
                                                              std::span<const GraphShaderSnapshot> shaders) {
    const std::optional<EStandardPipeline> pipeline = ResolvePipeline(identity);
    if (!pipeline || shaders.size() != 2 || depth != NGraphics::EPixelFormat::D32_FLOAT) {
        return std::nullopt;
    }

    const StandardShader& vertex = GetVertex(*pipeline);
    const StandardShader& fragment = GetFragment(*pipeline);
    if (shaders[0].Identity != NResources::ResourceIdentity{"shader", vertex.Key} ||
        shaders[1].Identity != NResources::ResourceIdentity{"shader", fragment.Key} ||
        shaders[0].Lease->GetStage() != vertex.Stage || shaders[1].Lease->GetStage() != fragment.Stage) {
        return std::nullopt;
    }

    NGraphics::GraphicsPipelineDescriptor descriptor;
    descriptor.VertexPushConstantBytes = 64;
    // Shader accepts typed handles. Preparation checks the resulting payload pointers
    // against these leases and retries if ResourceManager changed either version.
    for (const GraphShaderSnapshot& shader: shaders) {
        descriptor.Shaders.emplace_back(resources, shader.Lease.GetResource());
    }
    descriptor.VertexLayout.Bindings = {{0, sizeof(NResources::MeshVertex), NGraphics::EVertexInputRate::VERTEX}};
    descriptor.VertexLayout.Attributes = {
            {0, 0, NGraphics::EVertexFormat::FLOAT32_3, offsetof(NResources::MeshVertex, Position)},
    };
    if (*pipeline == EStandardPipeline::OPAQUE_TEXTURED) {
        descriptor.VertexLayout.Attributes.push_back(
                {1, 0, NGraphics::EVertexFormat::FLOAT32_2, offsetof(NResources::MeshVertex, Texcoord)});
        descriptor.MaterialBindings = {{0,
                                        NGraphics::EMaterialBindingType::CombinedImageSampler,
                                        NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Fragment),
                                        1}};
    }
    descriptor.RasterState.CullMode = NGraphics::ECullMode::NONE;
    descriptor.DepthState = {.TestEnabled = true, .WriteEnabled = true};
    descriptor.ColorAttachmentFormats = {color};
    descriptor.ColorBlendAttachments = {NGraphics::BlendAttachmentDescriptor{}};
    descriptor.DepthAttachmentFormat = depth;
    descriptor.Samples = samples;
    return descriptor;
}

} // namespace

GraphPipelineProvider NInternal::MakeStandardPipelineProvider(NResources::ResourceManager& resources) {
    return {
            .ResolveShaders = [&resources](const NResources::ResourceIdentity& identity)
                    -> std::optional<std::vector<NResources::ResourceHandle<NResources::ShaderArtifact>>> {
                const std::optional<EStandardPipeline> pipeline = ResolvePipeline(identity);
                if (!pipeline) {
                    return std::nullopt;
                }
                try {
                    return {{Request(resources, GetVertex(*pipeline)), Request(resources, GetFragment(*pipeline))}};
                } catch (const NCommon::Exception& error) {
                    if (error.code() == NCommon::EError::INVALID_ARGUMENT) {
                        return std::nullopt;
                    }
                    throw;
                }
            },
            .Describe = {},
            .DescribeDepth =
                    [&resources](const NResources::ResourceIdentity& identity,
                                 NGraphics::EPixelFormat color,
                                 NGraphics::EPixelFormat depth,
                                 NGraphics::ESampleCount samples,
                                 std::span<const GraphShaderSnapshot> shaders) {
                        return Describe(resources, identity, color, depth, samples, shaders);
                    },
    };
}

void LoadStandardGraphShaders(NResources::ResourceManager& resources) {
    for (const StandardShader* shader: {&VERTEX, &FRAGMENT, &TEXTURED_VERTEX, &TEXTURED_FRAGMENT}) {
        const NResources::ResourceHandle<NResources::ShaderArtifact> handle = Request(resources, *shader);
        auto artifact = std::make_shared<NResources::ShaderArtifact>(
                shader->Stage,
                std::vector<std::uint32_t>(shader->Words.begin(), shader->Words.end()));
        if (const auto operation = resources.TryBeginLoading(handle)) {
            resources.PublishReady(*operation, std::move(artifact));
        }
    }
}

} // namespace NRenderer

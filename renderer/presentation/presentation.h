#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <GraphicsEngine/graphics/frame_submission.h>
#include <GraphicsEngine/graphics/image.h>
#include <GraphicsEngine/graphics/material.h>
#include <GraphicsEngine/graphics/presentation.h>
#include <GraphicsEngine/renderer/render_graph.h>
#include <GraphicsEngine/renderer/standard_graph.h>
#include <GraphicsEngine/resources/image_data.h>
#include <GraphicsEngine/resources/mesh_data.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/resources/shader_artifact.h>

namespace NCommon {
class TaskSystem;
}

namespace NRenderer {
namespace NInternal {
class GraphCompletionAccess;
}

enum class EGraphRecordingMode {
    SERIAL,
    PARALLEL,
};

struct GraphRecordingConfig {
    EGraphRecordingMode Mode = EGraphRecordingMode::SERIAL;
    // Required for PARALLEL; the existing scheduler must outlive GraphPresentation.
    NCommon::TaskSystem* Executor = nullptr;
};

struct GraphShaderSnapshot {
    NResources::ResourceIdentity Identity;
    NResources::ResourceLease<NResources::ShaderArtifact> Lease;
};

struct GraphPipelineProvider {
    // Owner-thread metadata lookup. nullopt means the logical pipeline is unavailable.
    std::function<std::optional<std::vector<NResources::ResourceHandle<NResources::ShaderArtifact>>>(
            const NResources::ResourceIdentity&)>
            ResolveShaders;
    // Construct shaders from the supplied versions. The executor verifies that the
    // descriptor captured those exact artifacts and that the versions are still current.
    std::function<std::optional<NGraphics::GraphicsPipelineDescriptor>(const NResources::ResourceIdentity&,
                                                                       NGraphics::EPixelFormat,
                                                                       NGraphics::ESampleCount,
                                                                       std::span<const GraphShaderSnapshot>)>
            Describe;
    // Optional descriptor for a pass with a depth attachment. Legacy color providers
    // retain the original callback and are usable by color-only graphs.
    std::function<std::optional<NGraphics::GraphicsPipelineDescriptor>(const NResources::ResourceIdentity&,
                                                                       NGraphics::EPixelFormat,
                                                                       NGraphics::EPixelFormat,
                                                                       NGraphics::ESampleCount,
                                                                       std::span<const GraphShaderSnapshot>)>
            DescribeDepth = {};
};

enum class EGraphPreparationStatus {
    CAMERA_UNAVAILABLE,
    PIPELINE_UNAVAILABLE,
    DEPENDENCY_UNAVAILABLE,
    DEPENDENCY_CHANGED,
    UPLOAD_PENDING,
    UNSUPPORTED,
};

struct GraphPreparationDiagnostic {
    RenderObjectId Object;
    EGraphPreparationStatus Status = EGraphPreparationStatus::UNSUPPORTED;
    NResources::ResourceStatus Dependency = {};
    EResourceReadinessPolicy Policy = EResourceReadinessPolicy::SKIP_OBJECT;
};

struct GraphRenderResult {
    NGraphics::FrameSubmissionResult Submission;
    std::vector<GraphPreparationDiagnostic> Diagnostics;
};

// Main-thread graph coordinator with optional worker secondary recording. Window outlives this object.
// Available with Vulkan+GLFW. No native handles cross this boundary.
class GraphPresentation final {
public:
    GraphPresentation(NWindow::Window& window,
                      const NGraphics::PresentationConfig& config,
                      GraphRecordingConfig recording = {});
    ~GraphPresentation();
    GraphPresentation(const GraphPresentation&) = delete;
    GraphPresentation& operator=(const GraphPresentation&) = delete;

    void PrepareMesh(NResources::ResourceLease<NResources::MeshData> mesh);
    // Startup-only preparation: immutable RGBA8 images and samplers stay pinned until
    // shutdown. Image upload completes before publication; no waits occur in Render.
    // Prepare referenced images/samplers before their material. Existing materials
    // retain their original versions when a new resource version is prepared.
    void PrepareImage(NResources::ResourceManager& resources, NResources::ResourceHandle<NResources::ImageData> handle);
    void PrepareSampler(NResources::ResourceManager& resources,
                        NResources::ResourceHandle<NGraphics::SamplerDescriptor> handle);
    // SampledImage/Sampler/CombinedImageSampler bindings use immutable set zero.
    // Buffer bindings remain available in DescriptorManager, outside this executor.
    // VertexPushConstantBytes=64 passes column-major ViewProjection * WorldTransform at offset zero;
    // Vulkan clip-space Y conversion is applied by the executor.
    // zero means the shader does not consume a transform. Other ranges are rejected.
    void PrepareMaterial(NResources::ResourceLease<NGraphics::Material> material,
                         NGraphics::GraphicsPipelineDescriptor pipeline);
    [[nodiscard]] NGraphics::EPixelFormat GetColorFormat() const;
    void SetPresentationSize(int width, int height);

    // Called only after successful acquire, with a fresh target for that acquired image.
    // The producer must return a graph for exactly frame and this target. It is invoked
    // once on submission, never on NOT_READY/SUSPENDED retries. It must not mutate assets.
    // CPU recording joins only on the owner thread; workers never wait for tasks or GPU.
    // Small passes retain inline recording in PARALLEL mode. No extra GPU submissions are added.
    // Graph declarations are consumed synchronously; prepared assets survive GPU completion.
    using BuildGraph = std::function<CompiledGraph(const std::shared_ptr<const SwapchainGraphTarget>&)>;
    [[nodiscard]] NGraphics::FrameSubmissionResult Render(RenderFrameIdentity frame, const BuildGraph& build);
    // Consumes the immutable world and graph intent on the owner thread after acquire.
    // The provider is synchronous and metadata-only. Unready draws are skipped in
    // this submission; WSI retries preserve the caller's frame and invoke no callbacks.
    [[nodiscard]] GraphRenderResult Render(const RenderWorld& world,
                                           NResources::ResourceManager& resources,
                                           const GraphPipelineProvider& pipelines,
                                           const BuildGraph& build);
    // Standard 3D consumer. All three snapshots must identify the same frame.
    // Completion is returned unchanged from the existing acquired-target submission path.
    [[nodiscard]] GraphRenderResult Render(const RenderWorld& world,
                                           const RenderPlan& plan,
                                           const ViewSelection& view,
                                           NResources::ResourceManager& resources,
                                           const StandardGraphOptions& options = {});
    [[nodiscard]] bool IsCompleted(NGraphics::CompletionPoint completion) const;

private:
    [[nodiscard]] NGraphics::FrameSubmissionSetResult RenderWithCompletion(RenderFrameIdentity frame,
                                                                           const BuildGraph& build);
    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(const NGraphics::CompletionSet& completion) const;
    [[nodiscard]] NGraphics::ESubmissionDrainStatus DrainSubmissions(const NGraphics::CompletionSet& completion);

    friend class NInternal::GraphCompletionAccess;

    struct Preparation;
    [[nodiscard]] NGraphics::FrameSubmissionResult
    Render(RenderFrameIdentity frame, const BuildGraph& build, Preparation* preparation);
    class Impl;
    std::unique_ptr<Impl> m_impl;
    std::uint64_t m_owner;
};
// Install the built-in CPU shader artifacts in the existing ResourceManager.
// Call at startup, before submitting standard opaque materials.
void LoadStandardGraphShaders(NResources::ResourceManager& resources);

} // namespace NRenderer

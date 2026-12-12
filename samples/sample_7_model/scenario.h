#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>

#include <ecs/entity_ref.h>
#include <ecs/system_context.h>
#include <math/transform.h>
#include <renderer/render_components.h>
#include <resources/image_loader.h>
#include <resources/mesh_loader.h>
#include <samples/sample_5_triangle/scenario.h>
#include <samples/sample_6_textured/shaders.h>
#include <scene/scene.h>

namespace NModel {

class RotateModelSystem {
public:
    using Access = NEcs::NSystem::Access<NEcs::NSystem::Write<NRenderer::TransformComponent>,
                                         NEcs::NSystem::Read<NRenderer::RenderableComponent>,
                                         NEcs::NSystem::Write<NRenderer::CameraComponent>>;

    RotateModelSystem(const std::atomic<std::uint64_t>& frame, const std::atomic<float>& aspectRatio)
        : m_frame(frame)
        , m_aspectRatio(aspectRatio) {
    }

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        context.ForEach<NRenderer::TransformComponent, NRenderer::RenderableComponent>(
                [this](const NEcs::EntityRef&,
                       NRenderer::TransformComponent& transform,
                       const NRenderer::RenderableComponent&) {
                    transform.Value.Rotation =
                            NMath::AngleAxis(0.5F + static_cast<float>(m_frame.load()) * 0.01F, {0, 1, 0}) *
                            NMath::AngleAxis(-0.35F, {1, 0, 0});
                });
        context.ForEach<NRenderer::CameraComponent>([this](const NEcs::EntityRef&, NRenderer::CameraComponent& camera) {
            camera.Projection.AspectRatio = m_aspectRatio.load();
        });
    }

private:
    const std::atomic<std::uint64_t>& m_frame;
    const std::atomic<float>& m_aspectRatio;
};

struct Scene {
    NResources::ResourceManager Resources;
    NScene::Scene World;
    NResources::ResourceHandle<NResources::MeshData> Mesh;
    NResources::ResourceHandle<NGraphics::Material> Material;
    NResources::ResourceHandle<NResources::ImageData> Image;
    NResources::ResourceHandle<NGraphics::SamplerDescriptor> Sampler;

    NEcs::EntityRef Model;
    NEcs::EntityRef Camera;
    std::atomic<float> AspectRatio{4.0F / 3.0F};
    std::atomic<std::uint64_t> Frame{0};

    explicit Scene(const std::filesystem::path& directory = std::filesystem::path{__FILE__}.parent_path() / "assets") {
        Mesh = NResources::LoadMesh(Resources, {"mesh", "cube"}, directory / "cube.obj");
        Image = NResources::LoadImage(Resources, {"image", "checker"}, directory / "checker.png");
        if (!Resources.TryAcquire(Mesh)) {
            throw std::runtime_error{Resources.GetFailure(Mesh)->Message};
        }
        if (!Resources.TryAcquire(Image)) {
            throw std::runtime_error{Resources.GetFailure(Image)->Message};
        }
        Sampler = Resources.Request<NGraphics::SamplerDescriptor>({"sampler", "nearest"});
        Resources.PublishReady(Resources.BeginLoading(Sampler),
                               std::make_shared<NGraphics::SamplerDescriptor>(
                                       NGraphics::SamplerDescriptor{.MinFilter = NGraphics::ESamplerFilter::Nearest,
                                                                    .MagFilter = NGraphics::ESamplerFilter::Nearest}));
        Material = Resources.Request<NGraphics::Material>({"material", "textured"});
        Resources.PublishReady(Resources.BeginLoading(Material),
                               std::make_shared<NGraphics::Material>(
                                       NResources::ResourceIdentity{"pipeline", "textured"},
                                       std::vector<NGraphics::MaterialBindingLayoutEntry>{
                                               {0,
                                                NGraphics::EMaterialBindingType::CombinedImageSampler,
                                                NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Fragment)}},
                                       std::vector<NGraphics::MaterialBinding>{
                                               {.Binding = 0,
                                                .Type = NGraphics::EMaterialBindingType::CombinedImageSampler,
                                                .Buffer = {},
                                                .Image = {},
                                                .Sampler = {},
                                                .CombinedImageSampler = {Resources.GetIdentity(Image),
                                                                         Resources.GetIdentity(Sampler)}}}));
        Camera = World.CreateEntity()
                         .AddComponent<NRenderer::TransformComponent>(
                                 NRenderer::TransformComponent{.Value = {.Translation = {0, 0, 4}}})
                         .AddComponent<NRenderer::CameraComponent>(NRenderer::CameraComponent{
                                 .Projection = {1.04719755F, AspectRatio.load(), 0.1F, 100.0F}});
        Model = World.CreateEntity()
                        .AddComponent<NRenderer::TransformComponent>()
                        .AddComponent<NRenderer::RenderableComponent>(NRenderer::RenderableComponent{Mesh, Material});
        World.CommitPending();
        World.AddSystem<RotateModelSystem>(Frame, AspectRatio);
        Update(0);
    }

    // Only publish scalar window data from main. The worker owns component mutation.
    void SetViewport(int width, int height) {
        if (width > 0 && height > 0) {
            AspectRatio.store(static_cast<float>(width) / static_cast<float>(height));
        }
    }

    void Update(std::uint64_t frame) {
        Frame.store(frame);
        World.GetWorld().RunSystems();
    }

    NGraphics::GraphicsPipelineDescriptor Pipeline(NGraphics::EPixelFormat format) {
        auto shader = [&](NResources::EShaderStage stage, const std::vector<std::uint32_t>& words, const char* name) {
            const auto handle = Resources.Request<NResources::ShaderArtifact>({"shader", name});
            Resources.PublishReady(Resources.BeginLoading(handle),
                                   std::make_shared<NResources::ShaderArtifact>(stage, words));
            return NGraphics::Shader{Resources, handle};
        };
        NGraphics::GraphicsPipelineDescriptor desc;
        desc.VertexPushConstantBytes = 64;
        desc.Shaders = {shader(NResources::EShaderStage::VERTEX, NTextured::VERT_WORDS, "textured.vert"),
                        shader(NResources::EShaderStage::FRAGMENT, NTextured::FRAG_WORDS, "textured.frag")};
        desc.VertexLayout.Bindings = {{0, sizeof(NResources::MeshVertex), NGraphics::EVertexInputRate::VERTEX}};
        desc.VertexLayout.Attributes = {
                {0, 0, NGraphics::EVertexFormat::FLOAT32_3, 0},
                {1, 0, NGraphics::EVertexFormat::FLOAT32_2, offsetof(NResources::MeshVertex, Texcoord)}};
        // A convex closed mesh with back-face culling needs no depth attachment.
        desc.RasterState.CullMode = NGraphics::ECullMode::BACK;
        desc.ColorAttachmentFormats = {format};
        desc.ColorBlendAttachments.resize(1);
        return desc;
    }

    void Prepare(NRenderer::GraphPresentation& presentation) {
        presentation.PrepareImage(Resources, Image);
        presentation.PrepareSampler(Resources, Sampler);
        presentation.PrepareMesh(std::move(*Resources.TryAcquire(Mesh)));
        presentation.PrepareMaterial(std::move(*Resources.TryAcquire(Material)),
                                     Pipeline(presentation.GetColorFormat()));
    }
};
} // namespace NModel

#include "../../../../samples/sample_10_ecs/scenario.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/application/application_config.h>
#include <GraphicsEngine/application/service_manager.h>
#include <GraphicsEngine/application/view_registry.h>
#include <GraphicsEngine/assets/asset_meta.h>
#include <GraphicsEngine/assets/asset_registry.h>
#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/ecs/name_component.h>
#include <GraphicsEngine/ecs/system_context.h>
#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/graphics/buffer.h>
#include <GraphicsEngine/graphics/graphics_capabilities.h>
#include <GraphicsEngine/graphics/image.h>
#include <GraphicsEngine/graphics/material.h>
#include <GraphicsEngine/graphics/pipeline_key.h>
#include <GraphicsEngine/lib/common/change_tracker.h>
#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/resource_use_record.h>
#include <GraphicsEngine/lib/common/schema_codec.h>
#include <GraphicsEngine/lib/common/type_registry.h>
#include <GraphicsEngine/lib/logging/logger.h>
#include <GraphicsEngine/lib/thread/job.h>
#include <GraphicsEngine/lib/thread/task/frame_origin.h>
#include <GraphicsEngine/lib/thread/task/task_system.h>
static_assert(NCommon::FrameOrigin{3, 99}.FrameSequence == 99);

void CheckLoggingConsumer() {
    NLogging::Logger logger;
    logger.Start();
    static_cast<void>(logger.Log(NLogging::ESeverity::INFO, "package", "installed"));
    logger.Shutdown();
}
#include <GraphicsEngine/lib/thread/user_task.h>
#include <GraphicsEngine/math/transform.h>
#include <GraphicsEngine/renderer/render_graph.h>
#include <GraphicsEngine/renderer/view_selection.h>
#if __has_include(<GraphicsEngine/renderer/presentation/presentation.h>)
    #include <GraphicsEngine/renderer/presentation/presentation.h>
static_assert(!std::is_copy_constructible_v<NRenderer::GraphPresentation>);
#endif
#if __has_include(<GraphicsEngine/graphics/vulkan/frame_context.h>)
    #include <GraphicsEngine/graphics/vulkan/frame_context.h>
static_assert(!std::is_copy_constructible_v<NVulkan::VulkanWorkerContext>);
static_assert(std::is_constructible_v<NVulkan::VulkanFrameContextRing,
                                      const NVulkan::VulkanDevice&,
                                      std::size_t,
                                      const NCommon::TaskSystem&>);
#endif
#include <GraphicsEngine/renderer/renderer.h>
#include <GraphicsEngine/renderer/standard_graph.h>
#include <GraphicsEngine/resources/async_resource_loader.h>
#include <GraphicsEngine/resources/image_data.h>
#include <GraphicsEngine/resources/image_loader.h>
#include <GraphicsEngine/resources/mesh_loader.h>
#include <GraphicsEngine/resources/resource_io.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/resources/resource_memory.h>
#include <GraphicsEngine/resources/resource_observation.h>
#include <GraphicsEngine/resources/resource_use_record.h>
#include <GraphicsEngine/resources/shader_artifact_loader.h>
#include <GraphicsEngine/scene/dynamic_aabb_tree.h>
#include <GraphicsEngine/scene/scene.h>
#include <GraphicsEngine/scene/scene_manager.h>
#include <GraphicsEngine/scene/spatial_bounds.h>
#include <GraphicsEngine/scene/static_bvh.h>
#include <GraphicsEngine/window/window_runtime.h>
#include <GraphicsEngine/window/window_type.h>

struct InstalledPosition {
    int Value = 0;
};

struct InstalledVelocity {
    int Value = 0;
};

class InstalledMovementSystem {
public:
    using Access =
            NEcs::NSystem::Access<NEcs::NSystem::Write<InstalledPosition>, NEcs::NSystem::Read<InstalledVelocity>>;

    explicit InstalledMovementSystem(int& visited)
        : m_visited(visited) {
    }

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        for (auto [entity, position, velocity]: context.Query<InstalledPosition, InstalledVelocity>()) {
            (void)entity;
            position.Value += velocity.Value;
        }
        context.ForEach<InstalledPosition, InstalledVelocity>(
                [this](const NEcs::EntityRef&, InstalledPosition&, const InstalledVelocity&) { ++m_visited; });
    }

private:
    int& m_visited;
};

NRenderer::CompiledGraph BuildUserStandardGraph(const NRenderer::RenderPlan& plan,
                                                const std::shared_ptr<const NRenderer::SwapchainGraphTarget>& target) {
    return NRenderer::BuildStandardGraph(plan.GetFrame(), plan, std::nullopt, target);
}

// Instantiates the facade using only installed public headers.
class UserJobsConsumer: public NApplication::Application {
public:
    using Application::Application;

    void OnPostUpdate() override {
    }
    void MainAction() {
        RunOnMainThread([value = std::make_unique<int>(1)] { (void)value; });
    }
    NCommon::Job<std::unique_ptr<int>> StartJob() {
        return RunAsync([value = std::make_unique<int>(1)](std::stop_token) mutable { return std::move(value); });
    }
    NCommon::Job<int> StartCoroutine() {
        return Spawn(MakeTask(RunAsync([] { return 3; })));
    }

private:
    static NCommon::UserTask<int> MakeTask(NCommon::Job<int> input) {
        co_return co_await std::move(input);
    }
};

int main() {
    {
        NScene::Scene ecsSampleScene{"installed ECS sample"};
        NEcsSample::RunScenario(ecsSampleScene);
    }

    {
        NCommon::TypeRegistry metadata;
        metadata.Freeze();
        constexpr NCommon::CodecSchemaKey key{{101}, 1};
        const auto catalog = NCommon::CodecCatalog::Create(metadata,
                                                           {{key,
                                                             {{.Id = {1},
                                                               .Shape = {.Kind = NCommon::ECodecKind::BOOLEAN},
                                                               .Presence = NCommon::ECodecPresence::REQUIRED}}}});
        if (!catalog) {
            return 118;
        }
        const auto writer = catalog->FindIdentity(key);
        const NCommon::CodecRecord record{{{1}, {.Data = true}}};
        if (!writer) {
            return 119;
        }
        const auto encoded = catalog->Encode(*writer, record);
        if (!encoded) {
            return 120;
        }
        const auto decoded = catalog->Decode(*writer, *encoded);
        if (!decoded || *decoded != record) {
            return 121;
        }
    }

    {
        const auto root = std::filesystem::current_path() / "asset-metadata-sdk-fixture";
        if (!std::filesystem::create_directory(root))
            return 1;
        std::ofstream(root / "first") << "source";
        std::ofstream(root / "second") << "source";
        const NAssets::AssetMeta meta{.Id = *NAssets::AssetId::Parse("0123456789abcdef0123456789abcdef"),
                                      .Importer = "sdk",
                                      .Settings = {}};
        const auto created = NAssets::CreateMeta(root, "first", meta);
        const auto duplicate = NAssets::CreateMeta(root, "second", meta);
        const auto read = NAssets::ReadMeta(root / "first");
        NAssets::AssetRegistry registry;
        const auto refreshed = registry.Refresh(root, {{"first", "test"}});
        const auto snapshot = registry.Snapshot();
        const bool found = snapshot->Find(meta.Id) != nullptr && snapshot->Find("first") != nullptr &&
                           snapshot->FindTyped(meta.Id, "test");
        const std::array mounts{NAssets::AssetMount{"sdk", root}};
        const auto locator = NAssets::MakeAssetLocator("sdk", "first");
        const auto resolveType = [](std::string_view, const NAssets::AssetMeta&) { return "test"; };
        const auto discovery = registry.RefreshDiscovered(mounts, resolveType);
        const auto discovered = registry.Snapshot();
        const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(root / "first");
        std::ofstream(root / "first") << "edited";
        std::filesystem::last_write_time(root / "first", writeTime);
        const auto edited = registry.RefreshDiscovered(mounts, resolveType, {.MaxFileBytes = 6, .MaxTotalBytes = 6});
        std::filesystem::remove_all(root);
        if (!created || duplicate || !read || *read != meta || !refreshed || !found || !locator ||
            *locator != "sdk:first" || !discovery || discovery->Changes.size() != 1 ||
            discovery->Changes.front().Kind != NAssets::EAssetChange::MOVED || discovered->Find(*locator) == nullptr ||
            !edited || edited->Changes.size() != 1 || edited->Changes.front().Kind != NAssets::EAssetChange::MODIFIED)
            return 1;
    }
    {
        NResources::ResourceManager memory{NResources::ResourceMemoryBudget{sizeof(int)}};
        auto pending = memory.ReserveDecode("package", sizeof(int));
        auto handle = memory.Request<int>({"package", "memory"});
        auto operation = memory.BeginLoading(handle);
        memory.PublishReady(operation, std::make_shared<int>(1), &pending);
        if (memory.GetMemorySnapshot().Total.CacheBytes != sizeof(int) || pending.IsValid()) {
            return 1;
        }
    }

    {
        NScene::SceneManager scenes;
        const auto scene = scenes.CreateScene();
        auto lease = scenes.Acquire(scene);
        NScene::SpatialBoundsComponent bounds;
        bounds.Mobility = NScene::ESpatialMobility::STATIC;
        const auto entity = lease->CreateEntity().AddComponent<NScene::SpatialBoundsComponent>(bounds);
        lease->CommitPending();
        const auto records = NScene::CaptureSpatialRecords(scenes, scene);
        if (records.size() != 1 || records[0].Validity != NScene::ESpatialValidity::VALID ||
            records[0].Identity.Entity != entity.GetReference()) {
            return 115;
        }
        const auto index = NScene::StaticBvh::Build(scene, 1, records);
        const auto candidates = index.QueryRay({}).Candidates;
        if (candidates.size() != 1 || !NScene::IsSpatialCandidateAlive(scenes, candidates[0]) ||
            index.Refit(2, records).GetVersion() != 2) {
            return 116;
        }
        auto dynamicRecords = records;
        dynamicRecords[0].Mobility = NScene::ESpatialMobility::DYNAMIC;
        const auto dynamic = NScene::DynamicAabbTree::Build(scene, 1, dynamicRecords);
        const auto refreshed = dynamic.Refresh(2, dynamicRecords);
        if (refreshed.GetVersion() != 2 || refreshed.QueryRay({}).Candidates != candidates) {
            return 117;
        }
    }
    NCommon::TypeValue retainedType;
    {
        NCommon::TypeRegistry types;
        types.Register<std::unique_ptr<int>>({106}, "Consumer.UniqueInt");
        types.Freeze();
        const auto descriptor = types.Get<std::unique_ptr<int>>();
        if (descriptor->GetId() != NCommon::TypeId{106} || descriptor->GetCapabilities().Serializable ||
            descriptor->GetCapabilities().CopyConstructible) {
            return 106;
        }
        retainedType = types.Make<std::unique_ptr<int>>(std::make_unique<int>(106));
    }
    auto movedType = retainedType.MoveValue();
    if (retainedType.IsValid() || *movedType.Get<std::unique_ptr<int>>() != 106) {
        return 107;
    }
    {
        NApplication::ViewRegistry views;
        const auto mainView = views.GetMainView();
        views.SetFramebufferSize(mainView, 640, 480);
        if (!views.IsRegistered(mainView)) {
            return 92;
        }
        const NRenderer::ViewSelection selection{{}, 640, 480, std::nullopt};
        if (selection.GetCamera() || selection.GetWidth() != 640 || selection.GetHeight() != 480) {
            return 93;
        }
    }
    {
        NApplication::ServiceReference<int> service;
        {
            NApplication::ServiceManager services;
            services.Register<int>(90);
            service = services.Observe<int>();
            if (services.Start() != 1 || service.Get() != 90 || !services.Stop() || services.Start() != 2 ||
                std::as_const(services).Get<int>() != 90) {
                return 90;
            }
        }
        if (service.TryGet() != nullptr) {
            return 91;
        }
    }
    {
        NScene::Scene userScene;
        auto entity = userScene.CreateEntity("installed EntityRef")
                              .AddComponent<std::unique_ptr<int>>(std::make_unique<int>(82));
        if (!entity.IsPending() || entity.IsAlive() || entity.TryGetComponent<std::unique_ptr<int>>() != nullptr) {
            return 82;
        }
        userScene.CommitPending();
        if (*std::as_const(entity).GetComponent<std::unique_ptr<int>>() != 82 ||
            entity.GetComponent<NEcs::NameComponent>().Value != "installed EntityRef") {
            return 83;
        }
        entity.Disable();
        entity.DisableComponent<NEcs::NameComponent>();
        userScene.CommitPending();
        int included = 0;
        userScene.GetWorld().Query<const NEcs::NameComponent>().IncludeDisabled().ForEach(
                [&](auto identity, const NEcs::NameComponent&) {
                    if (identity.Index == entity.GetReference().Identity.Index &&
                        identity.Generation == entity.GetReference().Identity.Generation) {
                        ++included;
                    }
                });
        if (included != 1) {
            return 97;
        }
        included = 0;
        for (auto [reference, name]: userScene.GetWorld().Query<const NEcs::NameComponent>().IncludeDisabled()) {
            if (reference.GetReference() != entity.GetReference() || name.Value != "installed EntityRef") {
                return 95;
            }
        }
        int defaultMembers = 0;
        std::as_const(userScene.GetWorld())
                .ForEach<NEcs::NameComponent>(
                        [&](const NEcs::EntityRef&, const NEcs::NameComponent&) { ++defaultMembers; });
        if (defaultMembers != 0) {
            return 96;
        }
        userScene.GetWorld().Query<NEcs::NameComponent>().IncludeDisabled().ForEach(
                [&](NEcs::Entity, const NEcs::NameComponent&) { ++included; });
        if (entity.IsEnabled() || entity.IsComponentEnabled<NEcs::NameComponent>() || included != 1 ||
            !entity.HasComponent<NEcs::NameComponent>()) {
            return 94;
        }
        entity.Enable();
        entity.EnableComponent<NEcs::NameComponent>();
        userScene.CommitPending();
        if (!entity.IsEnabled() || !entity.IsComponentEnabled<NEcs::NameComponent>()) {
            return 95;
        }
        entity.Destroy();
        userScene.CommitPending();
        if (entity.IsAlive()) {
            return 84;
        }
    }
    {
        NScene::Scene scene;
        auto entity = scene.CreateEntity("installed movement")
                              .AddComponent<InstalledPosition>(InstalledPosition{3})
                              .AddComponent<InstalledVelocity>(InstalledVelocity{4});
        int visited = 0;
        scene.AddSystem<InstalledMovementSystem>(visited);
        scene.CommitPending();
        scene.GetWorld().RunSystems();
        if (visited != 1 || entity.GetComponent<InstalledPosition>().Value != 7) {
            return 98;
        }
        entity.Disable();
        scene.CommitPending();
        scene.GetWorld().RunSystems();
        if (visited != 1 || entity.GetComponent<InstalledPosition>().Value != 7) {
            return 99;
        }
        entity.Destroy();
        scene.CommitPending();
        if (entity.IsAlive()) {
            return 100;
        }
    }
    {
        NEcs::World userWorld;
        const NEcs::EntityReference pending = userWorld.QueueCreateEntity();
        userWorld.QueueAddComponent<std::unique_ptr<int>>(pending, std::make_unique<int>(7));
        userWorld.QueueSetComponentEnabled<std::unique_ptr<int>>(pending, false);
        userWorld.CommitPending();
        if (*userWorld.GetComponent<std::unique_ptr<int>>(pending.Identity) != 7 ||
            userWorld.IsComponentEnabled<std::unique_ptr<int>>(pending)) {
            return 70;
        }
        userWorld.QueueDestroyEntity(pending);
        userWorld.CommitPending();
    }
    NCommon::ChangeTracker changes;
    const NCommon::ChangeDomainKey domain{1, 1, 1};
    changes.RegisterDomain(domain);
    static_cast<void>(changes.PublishEpoch());
    if (!changes.CaptureChanges({}, domain).FullDirty) {
        return 1;
    }
    {
        NResources::ResourceManager resources;
        const auto resource = resources.Request<int>({"package", "observation"});
        const auto observation = resources.Observe(resource);
        if (observation.Status.State != NResources::EResourceState::UNLOADED || observation.Lease) {
            return 1;
        }
        NCommon::TaskSystem tasks{1};
        NResources::AsyncResourceLoader loader{resources, tasks};
        loader.PumpUploads();
        loader.Shutdown();
    }

    NRenderer::RenderGraphBuilder graphBuilder{{.Generation = 1}};
    const NRenderer::CompiledGraph graph = graphBuilder.Compile();
    graph.ValidateResources({.Generation = 1});
    NScene::SceneManager scenes;
    const auto scene = scenes.CreateScene("package consumer");
    scenes.Activate(scene);
    if (!scenes.AcquireActive() || scenes.GetActiveHandle() != scene) {
        return 1;
    }
    scenes.Unload(scene);
    NWindow::WindowRuntime runtime;
    NResources::ResourceManager resources;

    NApplication::ApplicationConfig config{
            .Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
    };

    config.Window.Size = {
            .Width = 640,
            .Height = 480,
    };

    const std::error_code error = NCommon::make_error_code(NCommon::EError::INVALID_STATE);
    NEcs::World world;
    const NEcs::Entity entity = world.CreateEntity();
    const NEcs::Entity child = world.CreateEntity();
    world.DeferReparent(world.GetEntityReference(child), world.GetEntityReference(entity));
    world.ApplyDeferredStructuralChanges();
    {
        const NEcs::TopologySnapshot topology = world.AcquireTopologySnapshot();
        if (topology.GetParent(world.GetEntityReference(child)) != world.GetEntityReference(entity)) {
            return 1;
        }
    }
    NCommon::TaskSystem ecsTasks{2};
    world.RegisterSystem({}, [](NEcs::World&) {}, NEcs::SystemSchedule{.Id = 1});
    world.RunSystems(ecsTasks);
    const bool supportsRequiredGraphics = NGraphics::SatisfiesRequirements(
            {
                    .Presentation = true,
                    .TimelineCompletion = true,
                    .MaxFramesInFlight = 2,
            },
            {
                    .Presentation = true,
                    .TimelineCompletion = false,
                    .MaxFramesInFlight = 1,
            });
    const NMath::Vec4 origin = NMath::ComposeTransform({}) * NMath::Vec4{.W = 1.0F};
    const NGraphics::BufferDescriptor buffer{
            .SizeBytes = 256,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Uniform),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
            .Lifetime = NGraphics::EBufferLifetime::Persistent,
    };
    const NGraphics::ImageDescriptor gpuImage{
            .Extent = {.Width = 1, .Height = 1, .Depth = 1},
            .Format = NGraphics::EImageFormat::RGBA8_UNORM,
            .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
            .Lifetime = NGraphics::EImageLifetime::Persistent,
    };
    const NGraphics::ImageViewDescriptor gpuImageView{
            .Format = NGraphics::EImageFormat::RGBA8_UNORM,
            .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
    };
    const NGraphics::SamplerDescriptor gpuSampler{
            .MinFilter = NGraphics::ESamplerFilter::Linear,
            .MagFilter = NGraphics::ESamplerFilter::Linear,
            .AddressModeU = NGraphics::ESamplerAddressMode::ClampToEdge,
    };
    const NGraphics::Material material{NResources::ResourceIdentity{"pipeline", "package"}};

    if (!error || !supportsRequiredGraphics || buffer.SizeBytes != 256 || gpuImage.Extent.Width != 1 ||
        gpuImageView.Aspects == 0 || gpuSampler.AddressModeU != NGraphics::ESamplerAddressMode::ClampToEdge ||
        material.GetPipeline().GetKey() != "package") {
        return 1;
    }

    const auto shader =
            resources.Request<NResources::ShaderArtifact>(NResources::ResourceIdentity{"shader", "package.spv"});
    const auto admitted = resources.TryBeginLoading(shader);
    if (!admitted || resources.TryBeginLoading(shader)) {
        return 1;
    }
    const auto operation = *admitted;
    const bool validSpirV = NResources::IsValidSpirVArtifact({0x07230203, 0x00010000, 0, 1, 0});

    resources.PublishReady(
            operation,
            std::make_shared<NResources::ShaderArtifact>(NResources::EShaderStage::VERTEX,
                                                         std::vector<std::uint32_t>{0x07230203, 0x00010000, 0, 1, 0}));

    const std::shared_ptr<const NResources::ShaderArtifact> artifact = resources.GetCpuResource(shader);
    NGraphics::GraphicsPipelineDescriptor pipelineDescriptor;
    pipelineDescriptor.Shaders.emplace_back(resources, shader);
    pipelineDescriptor.DepthAttachmentFormat = NGraphics::EPixelFormat::D32_FLOAT;
    const NGraphics::PipelineKey pipelineKey{pipelineDescriptor};
    if (pipelineKey != NGraphics::PipelineKey{pipelineDescriptor} ||
        pipelineKey.GetHash() != NGraphics::HashGraphicsPipelineDescriptor(pipelineDescriptor)) {
        return 1;
    }

    const NResources::ImageData image{
            1,
            1,
            NResources::EImagePixelFormat::RGBA8,
            std::vector<std::uint8_t>{255U, 0U, 0U, 255U},
    };
    const std::filesystem::path imagePath =
            std::filesystem::temp_directory_path() / "graphics-engine-package-image.ppm";
    {
        std::ofstream file{imagePath, std::ios::binary | std::ios::trunc};
        const std::vector<std::uint8_t> bytes =
                {'P', '6', '\n', '1', '\n', '1', '\n', '2', '5', '5', '\n', 255U, 0U, 0U};

        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    const auto loadedImage =
            NResources::LoadImage(resources, NResources::ResourceIdentity{"image", "package.ppm"}, imagePath);
    const std::shared_ptr<const NResources::ImageData> loadedImageData = resources.GetCpuResource(loadedImage);
    std::filesystem::remove(imagePath);

    const std::filesystem::path meshPath = std::filesystem::temp_directory_path() / "graphics-engine-package-mesh.obj";
    {
        std::ofstream file{meshPath};
        file << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
    }
    const auto loadedMesh =
            NResources::LoadMesh(resources, NResources::ResourceIdentity{"mesh", "package.obj"}, meshPath);
    const auto meshLease = resources.TryAcquire(loadedMesh);
    std::promise<std::shared_ptr<const NResources::ResourceIoResult>> ioDone;
    std::future<std::shared_ptr<const NResources::ResourceIoResult>> ioFuture = ioDone.get_future();
    NResources::ResourceIo io;
    const auto read = io.Read(meshPath, [&ioDone](std::shared_ptr<const NResources::ResourceIoResult> result) {
        ioDone.set_value(std::move(result));
    });
    const auto ioResult = ioFuture.get();
    io.Shutdown();
    if (!read.GetResult() || ioResult->Status != NResources::EResourceIoStatus::SUCCEEDED || !ioResult->Bytes ||
        ioResult->Bytes->empty()) {
        return 1;
    }
    std::filesystem::remove(meshPath);
    if (!meshLease || (*meshLease)->GetVertices().size() != 3 || (*meshLease)->GetIndices().size() != 3) {
        return 1;
    }

    return config.Window.Size.Width == 640 && config.Window.Size.Height == 480 && origin.W == 1.0F &&
                           world.IsAlive(entity) && artifact && validSpirV &&
                           artifact->GetStage() == NResources::EShaderStage::VERTEX && image.GetWidth() == 1U &&
                           image.GetPixels().size() == 4U && loadedImageData && loadedImageData->GetWidth() == 1U
                 ? 0
                 : 1;
}

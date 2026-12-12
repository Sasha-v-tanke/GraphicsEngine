#include <atomic>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/graphics/material.h>
#include <GraphicsEngine/renderer/render_components.h>
#include <GraphicsEngine/renderer/render_world.h>
#include <GraphicsEngine/renderer/renderer.h>
#include <GraphicsEngine/resources/mesh_data.h>
#include <GraphicsEngine/resources/resource_identity.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/scene/scene.h>
#include <engine/controller/frame_scheduler.h>
#include <engine/runtime/frame_runtime.h>
#include <gtest/gtest.h>
#include <renderer/extraction.h>
#include <tests/common/test_error.h>

namespace {

using NEngine::EngineConfig;
using NEngine::NController::FrameHandle;
using NEngine::NController::FrameScheduler;
using NGraphics::Material;
using NRenderer::CameraComponent;
using NRenderer::RenderableComponent;
using NRenderer::Renderer;
using NRenderer::RenderWorld;
using NRenderer::TransformComponent;
using NResources::MeshData;
using NResources::ResourceIdentity;
using NResources::ResourceManager;

std::shared_ptr<MeshData> MakeMeshPayload(int revision = 0) {
    std::vector<NResources::MeshVertex> vertices(3);
    vertices[0].Position[0] = static_cast<float>(revision);
    return std::make_shared<MeshData>(std::move(vertices),
                                      std::vector<std::uint32_t>{0, 1, 2},
                                      std::vector<std::uint8_t>(3));
}

NResources::ResourceHandle<MeshData>
MakeReadyMesh(ResourceManager& resources, ResourceIdentity identity, int revision = 0) {
    const NResources::ResourceHandle<MeshData> handle = resources.Request<MeshData>(std::move(identity));
    const NResources::ResourceOperation<MeshData> operation = resources.BeginLoading(handle);

    resources.PublishReady(operation, MakeMeshPayload(revision));

    return handle;
}

NResources::ResourceHandle<Material>
MakeReadyMaterial(ResourceManager& resources, ResourceIdentity identity, int revision = 0) {
    const NResources::ResourceHandle<Material> handle = resources.Request<Material>(std::move(identity));
    const NResources::ResourceOperation<Material> operation = resources.BeginLoading(handle);

    resources.PublishReady(
            operation,
            std::make_shared<Material>(ResourceIdentity{"pipeline", "material-" + std::to_string(revision)}));

    return handle;
}

FrameHandle BeginExtractionFrame(FrameScheduler& scheduler) {
    const std::optional<FrameHandle> frame = scheduler.TryAcquireFrame();

    EXPECT_TRUE(frame.has_value());

    if (!frame.has_value()) {
        return {};
    }

    scheduler.ArmFrame(*frame);
    scheduler.BeginUpdate(*frame);
    scheduler.EndUpdate(*frame);
    scheduler.SignalDraw(*frame);
    scheduler.BeginFinalize(*frame);

    return *frame;
}

class MoveRenderableSystem {
public:
    using Access =
            NEcs::NSystem::Access<NEcs::NSystem::Write<TransformComponent>, NEcs::NSystem::Read<RenderableComponent>>;

    explicit MoveRenderableSystem(int& visited)
        : m_visited(visited) {
    }

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        for (auto [entity, transform, renderable]: context.Query<TransformComponent, RenderableComponent>()) {
            (void)entity;
            (void)renderable;
            transform.Value.Translation.X += 2.0F;
        }
        context.ForEach<TransformComponent, RenderableComponent>(
                [this](const NEcs::EntityRef&, TransformComponent&, const RenderableComponent&) { ++m_visited; });
    }

private:
    int& m_visited;
};

TEST(RenderWorld, TypedSceneUpdateAndDeferredVisibilityAcrossExtraction) {
    ResourceManager resources;
    const auto mesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "typed-scene"});
    const auto material = MakeReadyMaterial(resources, ResourceIdentity{"material", "typed-scene"});
    NScene::Scene scene;
    scene.CreateEntity().AddComponent<TransformComponent>().AddComponent<CameraComponent>();
    auto object = scene.CreateEntity().AddComponent<TransformComponent>().AddComponent<RenderableComponent>(
            RenderableComponent{mesh, material});
    int visited = 0;
    scene.AddSystem<MoveRenderableSystem>(visited);
    EXPECT_TRUE(object.IsPending());
    scene.CommitPending();
    scene.GetWorld().RunSystems();
    EXPECT_EQ(visited, 1);

    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 4}};
    const FrameHandle firstFrame = BeginExtractionFrame(scheduler);
    const auto firstStorage = scheduler.GetFrameStorage(firstFrame);
    const RenderWorld& first = NRenderer::NInternal::ExtractRenderWorld(scene.GetWorld(), resources, firstStorage);
    ASSERT_EQ(first.GetObjects().size(), 1U);
    EXPECT_FLOAT_EQ(first.GetObjects()[0].WorldTransform.Translation.X, 2.0F);
    EXPECT_EQ(Renderer::Prepare(first, firstStorage.GetMemoryResource()).GetDrawCommands().size(), 1U);

    object.Disable();
    EXPECT_TRUE(object.IsEnabled());
    scene.CommitPending();
    const FrameHandle secondFrame = BeginExtractionFrame(scheduler);
    const auto secondStorage = scheduler.GetFrameStorage(secondFrame);
    const RenderWorld& second = NRenderer::NInternal::ExtractRenderWorld(scene.GetWorld(), resources, secondStorage);
    EXPECT_TRUE(second.GetObjects().empty());
    EXPECT_TRUE(Renderer::Prepare(second, secondStorage.GetMemoryResource()).GetDrawCommands().empty());
    EXPECT_EQ(first.GetObjects().size(), 1U);

    object.Enable();
    scene.CommitPending();
    const FrameHandle thirdFrame = BeginExtractionFrame(scheduler);
    const auto thirdStorage = scheduler.GetFrameStorage(thirdFrame);
    const RenderWorld& third = NRenderer::NInternal::ExtractRenderWorld(scene.GetWorld(), resources, thirdStorage);
    ASSERT_EQ(third.GetObjects().size(), 1U);

    object.Destroy();
    EXPECT_TRUE(object.IsAlive());
    scene.CommitPending();
    const FrameHandle fourthFrame = BeginExtractionFrame(scheduler);
    const auto fourthStorage = scheduler.GetFrameStorage(fourthFrame);
    const RenderWorld& fourth = NRenderer::NInternal::ExtractRenderWorld(scene.GetWorld(), resources, fourthStorage);
    EXPECT_FALSE(object.IsAlive());
    EXPECT_TRUE(fourth.GetObjects().empty());
    EXPECT_EQ(third.GetObjects().size(), 1U);
}

TEST(RenderWorld, RequiresDrawCheckpointBeforeExtraction) {
    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    ResourceManager resources;
    NEcs::World world;

    const FrameHandle frame = *scheduler.TryAcquireFrame();
    scheduler.ArmFrame(frame);
    scheduler.BeginUpdate(frame);
    scheduler.EndUpdate(frame);

    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);

    NTest::ExpectError(NCommon::EError::INVALID_STATE,
                       [&] { static_cast<void>(NRenderer::NInternal::ExtractRenderWorld(world, resources, storage)); });

    scheduler.SignalDraw(frame);

    NTest::ExpectError(NCommon::EError::INVALID_STATE,
                       [&] { static_cast<void>(NRenderer::NInternal::ExtractRenderWorld(world, resources, storage)); });

    scheduler.BeginFinalize(frame);

    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    EXPECT_TRUE(renderWorld.GetViews().empty());
    EXPECT_TRUE(renderWorld.GetObjects().empty());
}

TEST(RenderWorld, IsolatesWorldAndResourceMutationsAfterExtraction) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> firstMesh =
            MakeReadyMesh(resources, ResourceIdentity{"mesh", "first"}, 1);
    const NResources::ResourceHandle<MeshData> secondMesh =
            MakeReadyMesh(resources, ResourceIdentity{"mesh", "second"}, 2);
    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "first"}, 3);

    NEcs::World world;

    const NEcs::Entity camera = world.CreateEntity();
    world.AddComponent<TransformComponent>(camera,
                                           TransformComponent{
                                                   .Value =
                                                           NMath::Transform{
                                                                   .Translation = {.X = 0.0F, .Y = 2.0F, .Z = 5.0F},
                                                           },
                                           });
    world.AddComponent<CameraComponent>(camera,
                                        CameraComponent{
                                                .Projection =
                                                        NMath::PerspectiveProjection{
                                                                .VerticalFovRadians = 1.0F,
                                                                .AspectRatio = 1.5F,
                                                                .NearPlane = 0.1F,
                                                                .FarPlane = 500.0F,
                                                        },
                                        });

    const NEcs::Entity object = world.CreateEntity();
    world.AddComponent<TransformComponent>(object,
                                           TransformComponent{
                                                   .Value =
                                                           NMath::Transform{
                                                                   .Translation = {.X = 1.0F, .Y = 2.0F, .Z = 3.0F},
                                                           },
                                           });
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = firstMesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    ASSERT_EQ(renderWorld.GetViews().size(), 1);
    ASSERT_EQ(renderWorld.GetObjects().size(), 1);

    world.GetComponent<TransformComponent>(camera).Value.Translation.Y = 99.0F;
    world.GetComponent<CameraComponent>(camera).Projection.FarPlane = 42.0F;
    world.GetComponent<TransformComponent>(object).Value.Translation.X = 88.0F;
    world.GetComponent<RenderableComponent>(object).Mesh = secondMesh;
    world.DestroyEntity(object);

    const NRenderer::RenderView& view = renderWorld.GetViews().front();
    const NRenderer::RenderObject& renderObject = renderWorld.GetObjects().front();

    EXPECT_EQ(view.Id.Index, camera.Index);
    EXPECT_EQ(view.Id.Generation, camera.Generation);
    EXPECT_FLOAT_EQ(view.WorldTransform.Translation.Y, 2.0F);
    EXPECT_FLOAT_EQ(view.Projection.FarPlane, 500.0F);

    EXPECT_EQ(renderObject.Id.Index, object.Index);
    EXPECT_EQ(renderObject.Id.Generation, object.Generation);
    EXPECT_FLOAT_EQ(renderObject.WorldTransform.Translation.X, 1.0F);
    EXPECT_EQ(renderObject.Mesh.GetResource(), firstMesh);
    EXPECT_EQ(renderObject.Material.GetResource(), material);
    EXPECT_EQ(renderObject.Mesh->GetVertices().front().Position[0], 1);
    EXPECT_EQ(renderObject.Material->GetPipeline(), (ResourceIdentity{"pipeline", "material-3"}));
}

TEST(RenderWorld, RetainsResourceVersionUntilFrameRecycle) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = resources.Request<MeshData>(ResourceIdentity{"mesh", "retained"});
    const NResources::ResourceOperation<MeshData> firstMeshOperation = resources.BeginLoading(mesh);
    auto firstMeshPayload = MakeMeshPayload(1);
    std::weak_ptr<const MeshData> firstMeshLifetime = firstMeshPayload;

    resources.PublishReady(firstMeshOperation, firstMeshPayload);

    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "retained"}, 1);

    NEcs::World world;
    const NEcs::Entity object = world.CreateEntity();

    world.AddComponent<TransformComponent>(object);
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    ASSERT_EQ(renderWorld.GetObjects().size(), 1);

    const NRenderer::RenderObject& renderObject = renderWorld.GetObjects().front();
    const std::uint64_t retainedVersion = renderObject.Mesh.GetVersion();

    EXPECT_EQ(renderObject.Mesh.GetResource(), mesh);
    EXPECT_EQ(renderObject.Mesh->GetVertices().front().Position[0], 1);

    firstMeshPayload.reset();

    resources.RequestUnload(mesh);

    EXPECT_FALSE(resources.TryAcquire(mesh).has_value());
    EXPECT_FALSE(firstMeshLifetime.expired());

    resources.CompleteUnload(mesh);

    const NResources::ResourceOperation<MeshData> secondMeshOperation = resources.BeginLoading(mesh);

    resources.PublishReady(secondMeshOperation, MakeMeshPayload(2));

    std::optional<NResources::ResourceLease<MeshData>> currentMesh = resources.TryAcquire(mesh);

    ASSERT_TRUE(currentMesh.has_value());
    EXPECT_NE(currentMesh->GetVersion(), retainedVersion);
    EXPECT_EQ((*currentMesh)->GetVertices().front().Position[0], 2);

    EXPECT_EQ(renderObject.Mesh.GetVersion(), retainedVersion);
    EXPECT_EQ(renderObject.Mesh->GetVertices().front().Position[0], 1);
    EXPECT_FALSE(firstMeshLifetime.expired());

    scheduler.CompleteFrame(frame);
    scheduler.RecycleFrame(frame);

    EXPECT_TRUE(firstMeshLifetime.expired());
}

TEST(RenderWorld, RetainsResourceVersionAcrossMultipleFrameSlots) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = resources.Request<MeshData>(ResourceIdentity{"mesh", "shared"});
    const NResources::ResourceOperation<MeshData> meshOperation = resources.BeginLoading(mesh);
    auto meshPayload = MakeMeshPayload(1);
    std::weak_ptr<const MeshData> meshLifetime = meshPayload;

    resources.PublishReady(meshOperation, meshPayload);

    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "shared"}, 1);

    NEcs::World world;
    const NEcs::Entity object = world.CreateEntity();

    world.AddComponent<TransformComponent>(object);
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 2,
    }};

    const FrameHandle firstFrame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage firstStorage = scheduler.GetFrameStorage(firstFrame);
    const RenderWorld& firstWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, firstStorage);

    const FrameHandle secondFrame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage secondStorage = scheduler.GetFrameStorage(secondFrame);
    const RenderWorld& secondWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, secondStorage);

    ASSERT_EQ(firstWorld.GetObjects().size(), 1);
    ASSERT_EQ(secondWorld.GetObjects().size(), 1);
    ASSERT_EQ(firstWorld.GetResourceUseRecords().size(), 2U);
    ASSERT_EQ(secondWorld.GetResourceUseRecords().size(), 2U);
    EXPECT_EQ(firstWorld.GetObjects().front().Mesh.GetVersion(), secondWorld.GetObjects().front().Mesh.GetVersion());
    EXPECT_EQ(firstWorld.GetResourceUseRecords().front().GetVersion(),
              secondWorld.GetResourceUseRecords().front().GetVersion());

    meshPayload.reset();
    resources.RequestUnload(mesh);
    resources.CompleteUnload(mesh);

    EXPECT_FALSE(meshLifetime.expired());

    scheduler.CompleteFrame(firstFrame);
    scheduler.RecycleFrame(firstFrame);

    EXPECT_FALSE(meshLifetime.expired());

    scheduler.CompleteFrame(secondFrame);
    scheduler.RecycleFrame(secondFrame);

    EXPECT_TRUE(meshLifetime.expired());
}

TEST(RenderWorld, SkipsNewConsumersAfterResourceUnload) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = resources.Request<MeshData>(ResourceIdentity{"mesh", "unloaded"});
    const NResources::ResourceOperation<MeshData> meshOperation = resources.BeginLoading(mesh);

    resources.PublishReady(meshOperation, MakeMeshPayload(1));

    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "unloaded"}, 1);

    NEcs::World world;
    const NEcs::Entity object = world.CreateEntity();

    world.AddComponent<TransformComponent>(object);
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};

    resources.RequestUnload(mesh);

    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    EXPECT_TRUE(renderWorld.GetObjects().empty());
    EXPECT_TRUE(renderWorld.GetResourceUseRecords().empty());
}

TEST(RenderWorld, RejectsStalePublicResourceHandleDuringExtraction) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> staleMesh =
            MakeReadyMesh(resources, ResourceIdentity{"mesh", "stale"}, 1);
    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "stale"}, 1);

    resources.RequestUnload(staleMesh);
    resources.CompleteUnload(staleMesh);
    resources.Forget(staleMesh);

    static_cast<void>(resources.Request<MeshData>(ResourceIdentity{"mesh", "stale"}));

    NEcs::World world;
    const NEcs::Entity object = world.CreateEntity();

    world.AddComponent<TransformComponent>(object);
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = staleMesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);

    NTest::ExpectError(NCommon::EError::INVALID_STATE,
                       [&] { static_cast<void>(NRenderer::NInternal::ExtractRenderWorld(world, resources, storage)); });
}

TEST(RenderWorld, BindsSnapshotLifetimeToFrameSlotGeneration) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "slot"});
    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "slot"});

    NEcs::World world;

    const NEcs::Entity object = world.CreateEntity();
    world.AddComponent<TransformComponent>(object);
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};

    const FrameHandle firstFrame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage firstStorage = scheduler.GetFrameStorage(firstFrame);
    const RenderWorld& firstWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, firstStorage);
    const NRenderer::RenderFrameIdentity firstIdentity = firstWorld.GetFrame();

    ASSERT_EQ(firstWorld.GetObjects().size(), 1);

    scheduler.CompleteFrame(firstFrame);
    scheduler.RecycleFrame(firstFrame);

    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(firstStorage.GetState()); });

    const FrameHandle secondFrame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage secondStorage = scheduler.GetFrameStorage(secondFrame);
    const RenderWorld& secondWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, secondStorage);
    const NRenderer::RenderFrameIdentity secondIdentity = secondWorld.GetFrame();

    EXPECT_EQ(firstIdentity.FrameSlotIndex, secondIdentity.FrameSlotIndex);
    EXPECT_NE(firstIdentity.Generation, secondIdentity.Generation);
    EXPECT_NE(firstIdentity.ApplicationFrameIndex, secondIdentity.ApplicationFrameIndex);

    scheduler.CompleteFrame(secondFrame);
    scheduler.RecycleFrame(secondFrame);
}

TEST(Renderer, ProducesNoDrawCommandsWithoutViews) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "no-view"});
    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "no-view"});

    NEcs::World world;

    const NEcs::Entity object = world.CreateEntity();
    world.AddComponent<TransformComponent>(object);
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    const NRenderer::RenderPlan& plan = Renderer::Prepare(renderWorld, storage.GetMemoryResource());

    EXPECT_TRUE(plan.GetDrawCommands().empty());
    EXPECT_EQ(plan.GetFrame(), renderWorld.GetFrame());
}

TEST(Renderer, BuildsDrawCommandsForEveryViewObjectPair) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "visible"}, 7);
    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "visible"}, 8);

    NEcs::World world;

    const NEcs::Entity firstCamera = world.CreateEntity();
    world.AddComponent<TransformComponent>(firstCamera);
    world.AddComponent<CameraComponent>(firstCamera);

    const NEcs::Entity secondCamera = world.CreateEntity();
    world.AddComponent<TransformComponent>(secondCamera);
    world.AddComponent<CameraComponent>(secondCamera);

    const NEcs::Entity object = world.CreateEntity();
    world.AddComponent<TransformComponent>(object,
                                           TransformComponent{
                                                   .Value =
                                                           NMath::Transform{
                                                                   .Translation = {.X = 1.0F, .Y = 2.0F, .Z = 3.0F},
                                                           },
                                           });
    world.AddComponent<RenderableComponent>(object,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    ASSERT_EQ(renderWorld.GetObjects().size(), 1);
    const NRenderer::RenderObject& renderObject = renderWorld.GetObjects().front();

    const NRenderer::RenderPlan& plan = Renderer::Prepare(renderWorld, storage.GetMemoryResource());

    ASSERT_EQ(plan.GetDrawCommands().size(), 2);
    EXPECT_EQ(plan.GetDrawCommands()[0].ViewId.Index, firstCamera.Index);
    EXPECT_EQ(plan.GetDrawCommands()[1].ViewId.Index, secondCamera.Index);

    for (const NRenderer::DrawCommandData& command: plan.GetDrawCommands()) {
        EXPECT_EQ(command.ObjectId.Index, object.Index);
        EXPECT_FLOAT_EQ(command.WorldTransform.Translation.X, 1.0F);
        EXPECT_EQ(command.Mesh, mesh);
        EXPECT_EQ(command.MeshVersion, renderObject.Mesh.GetVersion());
        EXPECT_EQ(command.Material, material);
        EXPECT_EQ(command.MaterialVersion, renderObject.Material.GetVersion());
    }
}

TEST(Renderer, SortsDrawCommandsDeterministically) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> firstMesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "a"}, 1);
    const NResources::ResourceHandle<MeshData> secondMesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "b"}, 2);
    const NResources::ResourceHandle<Material> firstMaterial =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "a"}, 3);
    const NResources::ResourceHandle<Material> secondMaterial =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "b"}, 4);

    NEcs::World world;

    const NEcs::Entity camera = world.CreateEntity();
    world.AddComponent<TransformComponent>(camera);
    world.AddComponent<CameraComponent>(camera);

    const NEcs::Entity secondObject = world.CreateEntity();
    world.AddComponent<TransformComponent>(secondObject);
    world.AddComponent<RenderableComponent>(secondObject,
                                            RenderableComponent{
                                                    .Mesh = secondMesh,
                                                    .Material = secondMaterial,
                                            });

    const NEcs::Entity firstObject = world.CreateEntity();
    world.AddComponent<TransformComponent>(firstObject);
    world.AddComponent<RenderableComponent>(firstObject,
                                            RenderableComponent{
                                                    .Mesh = firstMesh,
                                                    .Material = firstMaterial,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    const NRenderer::RenderPlan& firstPlan = Renderer::Prepare(renderWorld, storage.GetMemoryResource());
    const NRenderer::RenderPlan& secondPlan = Renderer::Prepare(renderWorld, storage.GetMemoryResource());

    ASSERT_EQ(firstPlan.GetDrawCommands().size(), 2);
    ASSERT_EQ(secondPlan.GetDrawCommands().size(), 2);

    EXPECT_EQ(firstPlan.GetDrawCommands()[0].ObjectId.Index, firstObject.Index);
    EXPECT_EQ(firstPlan.GetDrawCommands()[0].ObjectId.Generation, firstObject.Generation);
    EXPECT_EQ(firstPlan.GetDrawCommands()[1].ObjectId.Index, secondObject.Index);
    EXPECT_EQ(firstPlan.GetDrawCommands()[1].ObjectId.Generation, secondObject.Generation);
    EXPECT_EQ(secondPlan.GetDrawCommands()[0].ObjectId, firstPlan.GetDrawCommands()[0].ObjectId);
    EXPECT_EQ(secondPlan.GetDrawCommands()[1].ObjectId, firstPlan.GetDrawCommands()[1].ObjectId);
}

TEST(Renderer, UsesObjectIdAsFinalSortTieBreak) {
    ResourceManager resources;
    const NResources::ResourceHandle<MeshData> mesh = MakeReadyMesh(resources, ResourceIdentity{"mesh", "tie"}, 1);
    const NResources::ResourceHandle<Material> material =
            MakeReadyMaterial(resources, ResourceIdentity{"material", "tie"}, 2);

    NEcs::World world;

    const NEcs::Entity camera = world.CreateEntity();
    world.AddComponent<TransformComponent>(camera);
    world.AddComponent<CameraComponent>(camera);

    const NEcs::Entity firstObject = world.CreateEntity();
    world.AddComponent<TransformComponent>(firstObject);
    world.AddComponent<RenderableComponent>(firstObject,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    const NEcs::Entity secondObject = world.CreateEntity();
    world.AddComponent<TransformComponent>(secondObject);
    world.AddComponent<RenderableComponent>(secondObject,
                                            RenderableComponent{
                                                    .Mesh = mesh,
                                                    .Material = material,
                                            });

    FrameScheduler scheduler{EngineConfig{
            .MaxActiveFrames = 1,
    }};
    const FrameHandle frame = BeginExtractionFrame(scheduler);
    const NEngine::NController::FrameStorage storage = scheduler.GetFrameStorage(frame);
    const RenderWorld& renderWorld = NRenderer::NInternal::ExtractRenderWorld(world, resources, storage);

    const NRenderer::RenderPlan& plan = Renderer::Prepare(renderWorld, storage.GetMemoryResource());

    ASSERT_EQ(plan.GetDrawCommands().size(), 2);
    EXPECT_EQ(plan.GetDrawCommands()[0].ObjectId.Index, firstObject.Index);
    EXPECT_EQ(plan.GetDrawCommands()[0].ObjectId.Generation, firstObject.Generation);
    EXPECT_EQ(plan.GetDrawCommands()[1].ObjectId.Index, secondObject.Index);
    EXPECT_EQ(plan.GetDrawCommands()[1].ObjectId.Generation, secondObject.Generation);
}

const RenderWorld* ExtractParallel(const NEcs::World& world,
                                   const ResourceManager& resources,
                                   const NEngine::NController::FrameStorage& storage,
                                   NCommon::TaskSystem& tasks,
                                   std::size_t chunkSize) {
    const RenderWorld* result = nullptr;
    NCommon::TaskHandle join;
    const auto root = tasks.Submit([&](NCommon::TaskContext& task) {
        join = NRenderer::NInternal::ScheduleRenderWorldExtraction(
                world,
                resources,
                storage,
                task,
                [&](const RenderWorld& snapshot) { result = &snapshot; },
                chunkSize);
    });
    tasks.Wait(root);
    EXPECT_EQ(tasks.GetStatus(root), NCommon::ETaskStatus::COMPLETED);
    if (!join.IsValid()) {
        return nullptr;
    }
    tasks.Wait(join);
    EXPECT_EQ(tasks.GetStatus(join), NCommon::ETaskStatus::COMPLETED);
    if (result != nullptr) {
        EXPECT_EQ(result->GetDelta().WorldId, world.GetEntityReference({}).WorldId);
    }
    return result;
}

TEST(RenderWorld, EnabledEntityAndComponentFlagsMatchAcrossSerialAndParallelExtraction) {
    ResourceManager resources;
    const auto mesh = MakeReadyMesh(resources, {"mesh", "enabled"});
    const auto material = MakeReadyMaterial(resources, {"material", "enabled"});
    NEcs::World world;
    for (unsigned mask = 0; mask < 16; ++mask) {
        const auto entity = world.CreateEntity();
        world.AddComponent<TransformComponent>(entity);
        world.AddComponent<CameraComponent>(entity);
        world.AddComponent<RenderableComponent>(entity, RenderableComponent{.Mesh = mesh, .Material = material});
        const auto identity = world.GetEntityReference(entity);
        if (mask & 1U) {
            world.QueueSetEnabled(identity, false);
        }
        if (mask & 2U) {
            world.QueueSetComponentEnabled<TransformComponent>(identity, false);
        }
        if (mask & 4U) {
            world.QueueSetComponentEnabled<RenderableComponent>(identity, false);
        }
        if (mask & 8U) {
            world.QueueSetComponentEnabled<CameraComponent>(identity, false);
        }
    }
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 3}};
    const auto pendingFrame = BeginExtractionFrame(scheduler);
    const auto& pending =
            NRenderer::NInternal::ExtractRenderWorld(world, resources, scheduler.GetFrameStorage(pendingFrame));
    EXPECT_EQ(pending.GetObjects().size(), 16U);
    EXPECT_EQ(pending.GetViews().size(), 16U);
    world.CommitPending();
    const auto serialFrame = BeginExtractionFrame(scheduler);
    const auto& serial =
            NRenderer::NInternal::ExtractRenderWorld(world, resources, scheduler.GetFrameStorage(serialFrame));
    ASSERT_EQ(serial.GetObjects().size(), 2U);
    ASSERT_EQ(serial.GetViews().size(), 2U);
    EXPECT_EQ(serial.GetObjects()[0].Id.Index, 0U);
    EXPECT_EQ(serial.GetObjects()[1].Id.Index, 8U);
    EXPECT_EQ(serial.GetViews()[0].Id.Index, 0U);
    EXPECT_EQ(serial.GetViews()[1].Id.Index, 4U);
    NCommon::TaskSystem tasks{2};
    const auto parallelFrame = BeginExtractionFrame(scheduler);
    const auto* parallel = ExtractParallel(world, resources, scheduler.GetFrameStorage(parallelFrame), tasks, 3);
    ASSERT_NE(parallel, nullptr);
    ASSERT_EQ(parallel->GetObjects().size(), serial.GetObjects().size());
    ASSERT_EQ(parallel->GetViews().size(), serial.GetViews().size());
    for (std::size_t index = 0; index < serial.GetObjects().size(); ++index) {
        EXPECT_EQ(parallel->GetObjects()[index].Id, serial.GetObjects()[index].Id);
        EXPECT_EQ(parallel->GetViews()[index].Id, serial.GetViews()[index].Id);
    }
    EXPECT_EQ(pending.GetObjects().size(), 16U);
}

TEST(RenderWorld, ParallelExtractionMatchesSerialAcrossUnevenChunksAndFrameSlots) {
    ResourceManager resources;
    const auto mesh = MakeReadyMesh(resources, {"mesh", "parallel"}, 7);
    const auto material = MakeReadyMaterial(resources, {"material", "parallel"}, 8);
    NEcs::World world;
    for (int index = 0; index < 1031; ++index) {
        const auto entity = world.CreateEntity();
        world.AddComponent<TransformComponent>(entity).Value.Translation.X = static_cast<float>(index);
        if (index % 13 == 0) {
            world.AddComponent<CameraComponent>(entity);
        }
        world.AddComponent<RenderableComponent>(
                entity,
                RenderableComponent{
                        .Mesh = index % 11 == 0 ? NResources::ResourceHandle<MeshData>{} : mesh,
                        .Material = material,
                });
    }
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 5}};
    const auto serialFrame = BeginExtractionFrame(scheduler);
    const auto& serial =
            NRenderer::NInternal::ExtractRenderWorld(world, resources, scheduler.GetFrameStorage(serialFrame));
    NCommon::TaskSystem tasks{4};
    for (const std::size_t chunkSize: {17U, 31U, 256U, 2048U}) {
        const auto parallelFrame = BeginExtractionFrame(scheduler);
        const auto* parallel =
                ExtractParallel(world, resources, scheduler.GetFrameStorage(parallelFrame), tasks, chunkSize);
        ASSERT_NE(parallel, nullptr);
        ASSERT_EQ(parallel->GetViews().size(), serial.GetViews().size());
        ASSERT_EQ(parallel->GetObjects().size(), serial.GetObjects().size());
        EXPECT_EQ(parallel->GetResourceUseRecords().size(), serial.GetResourceUseRecords().size());
        for (std::size_t index = 0; index < serial.GetViews().size(); ++index) {
            EXPECT_EQ(parallel->GetViews()[index].Id, serial.GetViews()[index].Id);
            EXPECT_EQ(parallel->GetViews()[index].WorldTransform.Translation.X,
                      serial.GetViews()[index].WorldTransform.Translation.X);
        }
        for (std::size_t index = 0; index < serial.GetObjects().size(); ++index) {
            const auto& expected = serial.GetObjects()[index];
            const auto& actual = parallel->GetObjects()[index];
            EXPECT_EQ(actual.Id, expected.Id);
            EXPECT_EQ(actual.WorldTransform.Translation.X, expected.WorldTransform.Translation.X);
            EXPECT_EQ(actual.Mesh.GetVersion(), expected.Mesh.GetVersion());
            EXPECT_EQ(actual.Material.GetVersion(), expected.Material.GetVersion());
        }
        EXPECT_NE(parallel->GetFrame(), serial.GetFrame());
        scheduler.AbortFrame(parallelFrame);
    }
}

TEST(RenderWorld, ParallelExtractionJoinsEmptyWorldWithOneWorker) {
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    ResourceManager resources;
    NEcs::World world;
    NCommon::TaskSystem tasks{1};
    const auto frame = BeginExtractionFrame(scheduler);
    const auto* snapshot = ExtractParallel(world, resources, scheduler.GetFrameStorage(frame), tasks, 256);
    ASSERT_NE(snapshot, nullptr);
    EXPECT_TRUE(snapshot->GetObjects().empty());
    EXPECT_TRUE(snapshot->GetViews().empty());
}

TEST(RenderWorld, ParallelExtractionDoesNotPublishOnChunkFailure) {
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    ResourceManager resources;
    ResourceManager otherResources;
    const auto foreignMesh = MakeReadyMesh(otherResources, {"mesh", "foreign"});
    const auto material = MakeReadyMaterial(resources, {"material", "valid"});
    NEcs::World world;
    for (int index = 0; index < 1031; ++index) {
        const auto entity = world.CreateEntity();
        world.AddComponent<TransformComponent>(entity);
        world.AddComponent<RenderableComponent>(entity, RenderableComponent{.Mesh = foreignMesh, .Material = material});
    }
    NCommon::TaskSystem tasks{4};
    const auto frame = BeginExtractionFrame(scheduler);
    bool published = false;
    NCommon::TaskHandle join;
    const auto root = tasks.Submit([&](NCommon::TaskContext& task) {
        join = NRenderer::NInternal::ScheduleRenderWorldExtraction(
                world,
                resources,
                scheduler.GetFrameStorage(frame),
                task,
                [&](const RenderWorld&) { published = true; },
                17);
    });
    tasks.Wait(root);
    ASSERT_TRUE(join.IsValid());
    tasks.Wait(join);
    EXPECT_EQ(tasks.GetStatus(join), NCommon::ETaskStatus::FAILED);
    EXPECT_FALSE(published);
    // The failed join has drained every chunk, so mutable World access is safe again.
    world.DestroyEntity({.Index = 0, .Generation = 1});
}

class ParallelExtractionRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    ParallelExtractionRuntime() {
        for (int index = 0; index < 1031; ++index) {
            const auto entity = World.CreateEntity();
            World.AddComponent<TransformComponent>(entity);
            World.AddComponent<CameraComponent>(entity);
        }
    }

    void Update(const NEngine::NRuntime::FrameContext&) override {
        ++Updates;
    }

    NCommon::TaskHandle ScheduleExtract(const NEngine::NRuntime::FrameContext& frame,
                                        NCommon::TaskContext& task) override {
        return NRenderer::NInternal::ScheduleRenderWorldExtraction(
                World,
                Resources,
                frame.GetStorage(),
                task,
                [this](const RenderWorld& snapshot) {
                    Snapshot = &snapshot;
                    Published.set_value();
                    if (Release.wait_for(std::chrono::seconds{2}) != std::future_status::ready) {
                        throw std::runtime_error{"Extraction test release timed out"};
                    }
                    if (FailAfterJoin) {
                        throw std::runtime_error{"Extraction publication failed"};
                    }
                },
                17);
    }

    void Draw(const NEngine::NRuntime::FrameContext&) override {
        EXPECT_EQ(Snapshot->GetViews().size(), 1031);
        ++Draws;
    }

    NEcs::World World;
    ResourceManager Resources;
    std::promise<void> Published;
    std::promise<void> ReleasePromise;
    std::shared_future<void> Release = ReleasePromise.get_future().share();
    std::atomic<int> Updates{0};
    std::atomic<int> Draws{0};
    const RenderWorld* Snapshot = nullptr;
    bool FailAfterJoin = false;
};

TEST(RenderWorld, EngineKeepsWorldClosedUntilParallelExtractionJoinCompletes) {
    auto runtime = std::make_unique<ParallelExtractionRuntime>();
    auto& runtimeRef = *runtime;
    auto published = runtimeRef.Published.get_future();
    auto engine = NEngine::NRuntime::EngineFactory::Create(EngineConfig{.MaxActiveFrames = 2, .WorkerCount = 1},
                                                           std::move(runtime));
    engine->Start();
    ASSERT_TRUE(engine->Update());
    ASSERT_TRUE(engine->Draw());
    ASSERT_EQ(published.wait_for(std::chrono::seconds{2}), std::future_status::ready);
    EXPECT_FALSE(engine->Update());
    EXPECT_EQ(runtimeRef.Updates.load(), 1);
    EXPECT_EQ(runtimeRef.Draws.load(), 0);
    runtimeRef.ReleasePromise.set_value();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    bool admitted = false;
    while (!admitted && std::chrono::steady_clock::now() < deadline) {
        admitted = engine->Update();
        std::this_thread::yield();
    }
    EXPECT_TRUE(admitted);
    engine->Stop();
    EXPECT_EQ(runtimeRef.Updates.load(), 2);
    EXPECT_EQ(runtimeRef.Draws.load(), 1);
    EXPECT_FALSE(engine->GetLastError().has_value());
}

TEST(RenderWorld, EngineDrainsFailedExtractionWithoutDrawingOrReopeningWorld) {
    auto runtime = std::make_unique<ParallelExtractionRuntime>();
    auto& runtimeRef = *runtime;
    runtimeRef.FailAfterJoin = true;
    auto published = runtimeRef.Published.get_future();
    auto engine = NEngine::NRuntime::EngineFactory::Create(EngineConfig{.MaxActiveFrames = 2, .WorkerCount = 4},
                                                           std::move(runtime));
    engine->Start();
    ASSERT_TRUE(engine->Update());
    ASSERT_TRUE(engine->Draw());
    ASSERT_EQ(published.wait_for(std::chrono::seconds{2}), std::future_status::ready);
    EXPECT_FALSE(engine->Update());
    runtimeRef.ReleasePromise.set_value();
    engine->Stop();
    EXPECT_EQ(runtimeRef.Updates.load(), 1);
    EXPECT_EQ(runtimeRef.Draws.load(), 0);
    ASSERT_TRUE(engine->GetLastError().has_value());
    EXPECT_EQ(engine->GetLastError()->Message, "Extraction publication failed");
}

TEST(RenderWorld, FailedSchedulingRootNeverStartsChunksOrPublishes) {
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    ResourceManager resources;
    NEcs::World world;
    const auto entity = world.CreateEntity();
    world.AddComponent<TransformComponent>(entity);
    world.AddComponent<CameraComponent>(entity);
    NCommon::TaskSystem tasks{4};
    const auto frame = BeginExtractionFrame(scheduler);
    bool published = false;
    NCommon::TaskHandle join;
    const auto root = tasks.Submit([&](NCommon::TaskContext& task) {
        join = NRenderer::NInternal::ScheduleRenderWorldExtraction(world,
                                                                   resources,
                                                                   scheduler.GetFrameStorage(frame),
                                                                   task,
                                                                   [&](const RenderWorld&) { published = true; });
        throw std::runtime_error{"Scheduling failed after graph submission"};
    });
    tasks.Wait(root);
    ASSERT_TRUE(join.IsValid());
    tasks.Wait(join);
    EXPECT_EQ(tasks.GetStatus(join), NCommon::ETaskStatus::CANCELLED);
    EXPECT_FALSE(published);
    world.DestroyEntity(entity);
}

TEST(RenderWorld, ParallelExtractionStressPreservesPreviousSlotSnapshot) {
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 2}};
    ResourceManager resources;
    NEcs::World world;
    for (int index = 0; index < 1003; ++index) {
        const auto entity = world.CreateEntity();
        world.AddComponent<TransformComponent>(entity);
        world.AddComponent<CameraComponent>(entity);
    }
    NCommon::TaskSystem tasks{4};
    const RenderWorld* previous = nullptr;
    FrameHandle previousFrame;
    for (int iteration = 0; iteration < 40; ++iteration) {
        world.Query<TransformComponent>([&](NEcs::Entity, TransformComponent& transform) {
            transform.Value.Translation.X = static_cast<float>(iteration);
        });
        const auto frame = BeginExtractionFrame(scheduler);
        const auto* snapshot = ExtractParallel(world, resources, scheduler.GetFrameStorage(frame), tasks, 64);
        ASSERT_NE(snapshot, nullptr);
        ASSERT_EQ(snapshot->GetViews().size(), 1003);
        for (std::size_t index = 0; index < snapshot->GetViews().size(); ++index) {
            EXPECT_EQ(snapshot->GetViews()[index].Id.Index, index);
            EXPECT_EQ(snapshot->GetViews()[index].WorldTransform.Translation.X, static_cast<float>(iteration));
        }
        if (previous != nullptr) {
            EXPECT_EQ(previous->GetViews()[0].WorldTransform.Translation.X, static_cast<float>(iteration - 1));
            scheduler.AbortFrame(previousFrame);
        }
        previous = snapshot;
        previousFrame = frame;
    }
}

const NRenderer::RenderPlan* PrepareParallel(const RenderWorld& world,
                                             std::pmr::memory_resource& memory,
                                             NCommon::TaskSystem& tasks,
                                             std::size_t chunkSize) {
    const NRenderer::RenderPlan* result = nullptr;
    NCommon::TaskHandle join;
    const auto root = tasks.Submit([&](NCommon::TaskContext& task) {
        join = Renderer::SchedulePrepare(
                world,
                memory,
                task,
                [&](const NRenderer::RenderPlan& plan) { result = &plan; },
                chunkSize);
    });
    tasks.Wait(root);
    EXPECT_EQ(tasks.GetStatus(root), NCommon::ETaskStatus::COMPLETED);
    if (!join.IsValid()) {
        return nullptr;
    }
    tasks.Wait(join);
    EXPECT_EQ(tasks.GetStatus(join), NCommon::ETaskStatus::COMPLETED);
    return result;
}

TEST(Renderer, ParallelPreparationMatchesSerialAndBatchesCompatibleInstances) {
    ResourceManager resources;
    const auto firstMesh = MakeReadyMesh(resources, {"mesh", "first"}, 1);
    const auto secondMesh = MakeReadyMesh(resources, {"mesh", "second"}, 2);
    const auto firstMaterial = MakeReadyMaterial(resources, {"material", "first"}, 1);
    const auto secondMaterial = MakeReadyMaterial(resources, {"material", "second"}, 2);
    NEcs::World world;
    for (int index = 0; index < 3; ++index) {
        const auto entity = world.CreateEntity();
        world.AddComponent<TransformComponent>(entity);
        world.AddComponent<CameraComponent>(entity).Projection = {1.0F, 1.0F + static_cast<float>(index), 0.1F, 100.0F};
        world.GetComponent<TransformComponent>(entity).Value.Translation.Z = 4.0F;
    }
    for (int index = 0; index < 2053; ++index) {
        const auto entity = world.CreateEntity();
        world.AddComponent<TransformComponent>(entity).Value.Translation.X = static_cast<float>(index);
        world.AddComponent<RenderableComponent>(
                entity,
                RenderableComponent{.Mesh = index % 2 == 0 ? firstMesh : secondMesh,
                                    .Material = index % 3 == 0 ? firstMaterial : secondMaterial});
    }
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    const auto frame = BeginExtractionFrame(scheduler);
    const auto& snapshot = NRenderer::NInternal::ExtractRenderWorld(world, resources, scheduler.GetFrameStorage(frame));
    std::pmr::monotonic_buffer_resource serialMemory;
    const auto& serial = Renderer::Prepare(snapshot, serialMemory);
    ASSERT_EQ(serial.GetDrawCommands().size(), 6159);
    ASSERT_EQ(serial.GetBatches().size(), 12);
    std::size_t covered = 0;
    for (const auto& batch: serial.GetBatches()) {
        EXPECT_EQ(batch.FirstCommand, covered);
        ASSERT_GT(batch.CommandCount, 1);
        const auto& first = serial.GetDrawCommands()[batch.FirstCommand];
        for (std::size_t index = 0; index < batch.CommandCount; ++index) {
            const auto& command = serial.GetDrawCommands()[batch.FirstCommand + index];
            EXPECT_EQ(command.ViewId, first.ViewId);
            EXPECT_EQ(command.Mesh, first.Mesh);
            EXPECT_EQ(command.Material, first.Material);
            EXPECT_EQ(command.MeshVersion, first.MeshVersion);
            EXPECT_EQ(command.MaterialVersion, first.MaterialVersion);
        }
        covered += batch.CommandCount;
    }
    EXPECT_EQ(covered, serial.GetDrawCommands().size());
    for (const auto workers: {1U, 4U}) {
        NCommon::TaskSystem tasks{workers};
        for (const auto chunkSize: {64U, 256U, 1024U, 8192U}) {
            std::pmr::monotonic_buffer_resource parallelMemory;
            const auto* parallel = PrepareParallel(snapshot, parallelMemory, tasks, chunkSize);
            ASSERT_NE(parallel, nullptr);
            ASSERT_EQ(parallel->GetDrawCommands().size(), serial.GetDrawCommands().size());
            ASSERT_EQ(parallel->GetBatches().size(), serial.GetBatches().size());
            EXPECT_EQ(parallel->GetFrame(), serial.GetFrame());
            for (std::size_t index = 0; index < serial.GetDrawCommands().size(); ++index) {
                const auto& actual = parallel->GetDrawCommands()[index];
                const auto& expected = serial.GetDrawCommands()[index];
                EXPECT_EQ(actual.ViewId, expected.ViewId);
                EXPECT_EQ(actual.ObjectId, expected.ObjectId);
                EXPECT_EQ(actual.WorldTransform.Translation.X, expected.WorldTransform.Translation.X);
                EXPECT_EQ(actual.ViewProjection.GetValues(), expected.ViewProjection.GetValues());
                EXPECT_EQ(actual.Mesh, expected.Mesh);
                EXPECT_EQ(actual.Material, expected.Material);
                EXPECT_EQ(actual.MeshVersion, expected.MeshVersion);
                EXPECT_EQ(actual.MaterialVersion, expected.MaterialVersion);
            }
            for (std::size_t index = 0; index < serial.GetBatches().size(); ++index) {
                EXPECT_EQ(parallel->GetBatches()[index].FirstCommand, serial.GetBatches()[index].FirstCommand);
                EXPECT_EQ(parallel->GetBatches()[index].CommandCount, serial.GetBatches()[index].CommandCount);
            }
        }
    }
}

TEST(Renderer, EmptyParallelPreparationPublishesNoBatches) {
    ResourceManager resources;
    NEcs::World world;
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    const auto frame = BeginExtractionFrame(scheduler);
    const auto& snapshot = NRenderer::NInternal::ExtractRenderWorld(world, resources, scheduler.GetFrameStorage(frame));
    NCommon::TaskSystem tasks{1};
    std::pmr::monotonic_buffer_resource memory;
    const auto* plan = PrepareParallel(snapshot, memory, tasks, 256);
    ASSERT_NE(plan, nullptr);
    EXPECT_TRUE(plan->GetDrawCommands().empty());
    EXPECT_TRUE(plan->GetBatches().empty());
}

class ParallelPreparationRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    explicit ParallelPreparationRuntime(int objectCount = 2053) {
        const auto mesh = MakeReadyMesh(Resources, {"mesh", "preparation"});
        const auto material = MakeReadyMaterial(Resources, {"material", "preparation"});
        const auto camera = World.CreateEntity();
        World.AddComponent<TransformComponent>(camera);
        World.AddComponent<CameraComponent>(camera);
        for (int index = 0; index < objectCount; ++index) {
            const auto entity = World.CreateEntity();
            World.AddComponent<TransformComponent>(entity);
            World.AddComponent<RenderableComponent>(entity, RenderableComponent{.Mesh = mesh, .Material = material});
        }
    }

    void Update(const NEngine::NRuntime::FrameContext&) override {
        ++Updates;
    }

    void Extract(const NEngine::NRuntime::FrameContext& frame) override {
        Snapshot = &NRenderer::NInternal::ExtractRenderWorld(World, Resources, frame.GetStorage());
    }

    void Draw(const NEngine::NRuntime::FrameContext&) override {
        ADD_FAILURE() << "Scheduled draw must bypass serial Draw";
    }

    NCommon::TaskHandle ScheduleDraw(const NEngine::NRuntime::FrameContext& frame,
                                     NCommon::TaskContext& task) override {
        return Renderer::SchedulePrepare(
                *Snapshot,
                frame.GetMemoryResource(),
                task,
                [this](const NRenderer::RenderPlan& plan) {
                    EXPECT_EQ(plan.GetDrawCommands().size(), 2053);
                    EXPECT_EQ(plan.GetBatches().size(), 1);
                    Prepared.set_value();
                    if (Release.wait_for(std::chrono::seconds{2}) != std::future_status::ready) {
                        throw std::runtime_error{"Preparation release timed out"};
                    }
                    if (FailPreparation) {
                        throw std::runtime_error{"Preparation failed"};
                    }
                    ++Draws;
                },
                64);
    }

    NEcs::World World;
    ResourceManager Resources;
    const RenderWorld* Snapshot = nullptr;
    std::promise<void> Prepared;
    std::promise<void> ReleasePromise;
    std::shared_future<void> Release = ReleasePromise.get_future().share();
    std::atomic<int> Updates{0};
    std::atomic<int> Draws{0};
    bool FailPreparation = false;
};

TEST(Renderer, EngineRetainsFrameUntilScheduledPreparationCompletes) {
    auto runtime = std::make_unique<ParallelPreparationRuntime>();
    auto& runtimeRef = *runtime;
    auto prepared = runtimeRef.Prepared.get_future();
    auto engine = NEngine::NRuntime::EngineFactory::Create(EngineConfig{.MaxActiveFrames = 1, .WorkerCount = 1},
                                                           std::move(runtime));
    engine->Start();
    ASSERT_TRUE(engine->Update());
    ASSERT_TRUE(engine->Draw());
    ASSERT_EQ(prepared.wait_for(std::chrono::seconds{2}), std::future_status::ready);
    EXPECT_TRUE(engine->CanAcceptUpdate());
    EXPECT_FALSE(engine->Update());
    EXPECT_EQ(runtimeRef.Draws.load(), 0);
    runtimeRef.ReleasePromise.set_value();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    bool admitted = false;
    while (!admitted && std::chrono::steady_clock::now() < deadline) {
        admitted = engine->Update();
        std::this_thread::yield();
    }
    EXPECT_TRUE(admitted);
    engine->Stop();
    EXPECT_EQ(runtimeRef.Updates.load(), 2);
    EXPECT_EQ(runtimeRef.Draws.load(), 1);
    EXPECT_FALSE(engine->GetLastError().has_value());
}

TEST(Renderer, EngineObservesPreparationFailureThroughAdmissionPolling) {
    auto runtime = std::make_unique<ParallelPreparationRuntime>();
    auto& runtimeRef = *runtime;
    runtimeRef.FailPreparation = true;
    runtimeRef.ReleasePromise.set_value();
    auto engine = NEngine::NRuntime::EngineFactory::Create(EngineConfig{.MaxActiveFrames = 1, .WorkerCount = 4},
                                                           std::move(runtime));
    engine->Start();
    ASSERT_TRUE(engine->Update());
    ASSERT_TRUE(engine->Draw());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (engine->GetState() == NEngine::EEngineState::RUNNING && std::chrono::steady_clock::now() < deadline) {
        try {
            static_cast<void>(engine->CanAcceptUpdate());
        } catch (const NCommon::Exception&) {
        }
        std::this_thread::yield();
    }
    EXPECT_EQ(engine->GetState(), NEngine::EEngineState::STOPPING);
    ASSERT_TRUE(engine->GetLastError().has_value());
    EXPECT_EQ(engine->GetLastError()->Message, "Preparation failed");
    EXPECT_EQ(runtimeRef.Draws.load(), 0);
}

TEST(Renderer, LargeScenePreparationStressKeepsStableBatches) {
    ParallelPreparationRuntime scene{12013};
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    const auto frame = BeginExtractionFrame(scheduler);
    const auto& snapshot =
            NRenderer::NInternal::ExtractRenderWorld(scene.World, scene.Resources, scheduler.GetFrameStorage(frame));
    NCommon::TaskSystem tasks{4};
    for (int iteration = 0; iteration < 16; ++iteration) {
        std::pmr::monotonic_buffer_resource memory;
        const auto* plan = PrepareParallel(snapshot, memory, tasks, iteration % 2 == 0 ? 127 : 4096);
        ASSERT_NE(plan, nullptr);
        ASSERT_EQ(plan->GetDrawCommands().size(), 12013);
        ASSERT_EQ(plan->GetBatches().size(), 1);
        EXPECT_EQ(plan->GetBatches()[0].FirstCommand, 0);
        EXPECT_EQ(plan->GetBatches()[0].CommandCount, 12013);
        for (std::size_t index = 0; index < plan->GetDrawCommands().size(); ++index) {
            EXPECT_EQ(plan->GetDrawCommands()[index].ObjectId.Index, index + 1);
        }
    }
}

TEST(Renderer, FailedSchedulingDoesNotPublishPreparation) {
    ParallelPreparationRuntime scene;
    FrameScheduler scheduler{EngineConfig{.MaxActiveFrames = 1}};
    const auto frame = BeginExtractionFrame(scheduler);
    const auto& snapshot =
            NRenderer::NInternal::ExtractRenderWorld(scene.World, scene.Resources, scheduler.GetFrameStorage(frame));
    NCommon::TaskSystem tasks{4};
    std::pmr::monotonic_buffer_resource memory;
    bool published = false;
    NCommon::TaskHandle join;
    const auto root = tasks.Submit([&](NCommon::TaskContext& task) {
        join = Renderer::SchedulePrepare(
                snapshot,
                memory,
                task,
                [&](const NRenderer::RenderPlan&) { published = true; },
                64);
        throw std::runtime_error{"Preparation scheduling failed"};
    });
    tasks.Wait(root);
    ASSERT_TRUE(join.IsValid());
    tasks.Wait(join);
    EXPECT_EQ(tasks.GetStatus(join), NCommon::ETaskStatus::CANCELLED);
    EXPECT_FALSE(published);
}

} // namespace

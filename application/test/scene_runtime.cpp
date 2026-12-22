#include "../../samples/sample_10_ecs/scenario.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include <application/runtime/scene_runtime.h>
#include <ecs/system_context.h>
#include <engine/controller/frame_scheduler.h>
#include <engine/runtime/update_completion.h>
#include <engine/runtime/world_update.h>
#include <graphics/material.h>
#include <gtest/gtest.h>
#include <renderer/extraction.h>
#include <renderer/render_components.h>
#include <resources/async_resource_loader.h>
#include <resources/mesh_loader.h>

namespace {

template<typename Predicate>
bool Eventually(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

struct ReadGate {
    std::mutex Mutex;
    std::condition_variable_any Wake;
    std::atomic_bool Entered = false;
    bool Open = false;

    NResources::ResourceIoBytes Read(const std::stop_token& stop) {
        Entered = true;
        std::unique_lock lock{Mutex};
        Wake.wait(lock, stop, [&] { return Open; });
        const std::string obj = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
        const auto bytes = std::as_bytes(std::span{obj});
        return {bytes.begin(), bytes.end()};
    }
    void Release() {
        std::lock_guard lock{Mutex};
        Open = true;
        Wake.notify_all();
    }
};

struct HeldFrame {
    NApplication::NRuntime::ScenePublication Publication;
    const NRenderer::RenderWorld* Snapshot = nullptr;
    std::optional<NApplication::ViewSnapshot> View;
    std::size_t Commands = 0;
    std::promise<void> Gpu;
    bool Completed = false;
};

struct GpuConsumer {
    std::mutex Mutex;
    std::vector<std::shared_ptr<HeldFrame>> Frames;

    void Consume(const NEngine::NRuntime::FrameContext& frame,
                 const NApplication::NRuntime::ScenePublication& publication,
                 const NRenderer::RenderWorld& snapshot,
                 const NRenderer::RenderPlan& plan,
                 const NApplication::ViewSnapshot* view = nullptr) {
        auto held = std::make_shared<HeldFrame>();
        held->Publication = publication;
        held->Snapshot = &snapshot;
        if (view != nullptr) {
            held->View = *view;
        }
        held->Commands = plan.GetDrawCommands().size();
        frame.RegisterGpuCompletion(held->Gpu.get_future().share());
        std::lock_guard lock{Mutex};
        Frames.push_back(std::move(held));
    }
    std::size_t Count() {
        std::lock_guard lock{Mutex};
        return Frames.size();
    }
    std::shared_ptr<HeldFrame> Get(std::size_t index) {
        std::lock_guard lock{Mutex};
        return Frames.at(index);
    }
    void Complete(std::size_t index) {
        std::lock_guard lock{Mutex};
        const auto& frame = Frames.at(index);
        if (!frame->Completed) {
            frame->Snapshot = nullptr;
            frame->Completed = true;
            frame->Gpu.set_value();
        }
    }
    void Drain() {
        for (std::size_t i = 0; i < Count(); ++i) {
            Complete(i);
        }
    }
};

class SceneSwitching: public testing::TestWithParam<std::size_t> {};

struct SpawnCameraSystem {
    using Access = NEcs::NSystem::Access<NEcs::NSystem::Write<NRenderer::CameraComponent>,
                                         NEcs::NSystem::Write<NRenderer::TransformComponent>>;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 1;

    static void Update(NEcs::NSystem::SystemContext<Access>& context) {
        context.CreateEntity().AddComponent<NRenderer::TransformComponent>().AddComponent<NRenderer::CameraComponent>();
    }
};

TEST(SceneRuntime, InitialAndSystemCreatesAreCommittedBeforeExtraction) {
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t slots: {1U, 2U, 3U}) {
            SCOPED_TRACE(testing::Message{} << "workers=" << workers << ", slots=" << slots);
            NResources::ResourceManager resources;
            NScene::SceneManager scenes;
            const auto scene = scenes.CreateScene("pending");
            auto source = scenes.Acquire(scene);
            const auto initial = source->CreateEntity()
                                         .AddComponent<NRenderer::TransformComponent>()
                                         .AddComponent<NRenderer::CameraComponent>();
            source->AddSystem<SpawnCameraSystem>();
            EXPECT_TRUE(initial.IsPending());
            GpuConsumer gpu;
            auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
                    resources,
                    [&](const auto& frame, const auto& publication, const auto& snapshot, const auto& plan) {
                        gpu.Consume(frame, publication, snapshot, plan);
                    },
                    [&] { gpu.Drain(); });
            auto* host = runtime.get();
            auto engine = NEngine::NRuntime::EngineFactory::Create({slots, workers}, std::move(runtime));
            engine->Start();
            const auto frame = host->TryBeginFrame(*engine, scenes, [&](auto& registry) { registry.Activate(scene); });
            ASSERT_TRUE(frame);
            ASSERT_TRUE(engine->CompleteUserUpdate(*frame));
            ASSERT_TRUE(engine->Draw());
            ASSERT_TRUE(Eventually([&] { return gpu.Count() == 1 || engine->GetLastError().has_value(); }));
            ASSERT_FALSE(engine->GetLastError());
            ASSERT_EQ(gpu.Get(0)->Snapshot->GetViews().size(), 2U);
            EXPECT_FALSE(initial.IsPending());
            engine->Stop();
            EXPECT_FALSE(engine->GetLastError());
        }
    }
}

TEST(SceneRuntime, SharedEcsSampleAcrossWorkerAndSlotMatrix) {
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t slots: {1U, 2U}) {
            SCOPED_TRACE(testing::Message{} << "workers=" << workers << ", slots=" << slots);
            NResources::ResourceManager resources;
            NScene::SceneManager scenes;
            const auto handle = scenes.CreateScene("ECS acceptance");
            auto source = scenes.Acquire(handle);
            const std::weak_ptr<NScene::Scene> lifetime = source;
            NEcs::EntityRef mover;
            NEcs::EntityRef stationary;
            GpuConsumer gpu;
            auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
                    resources,
                    [&](const auto& frame, const auto& publication, const auto& snapshot, const auto& plan) {
                        gpu.Consume(frame, publication, snapshot, plan);
                    },
                    [&] { gpu.Drain(); });
            auto* host = runtime.get();
            auto engine = NEngine::NRuntime::EngineFactory::Create({slots, workers}, std::move(runtime));
            engine->Start();
            std::size_t count = 0;
            const auto admit = [&](const auto& publish) {
                std::optional<NEngine::FrameKey> frame;
                NEcsSample::Require(Eventually([&] {
                    frame = host->TryBeginFrame(*engine, scenes, publish);
                    return frame.has_value() || engine->GetLastError().has_value();
                }));
                NEcsSample::Require(frame.has_value() && !engine->GetLastError());
                NEcsSample::Require(engine->CompleteUserUpdate(*frame));
                NEcsSample::Require(engine->Draw());
                ++count;
                NEcsSample::Require(Eventually([&] {
                    return gpu.Count() == count || engine->GetLastError().has_value();
                }));
                NEcsSample::Require(!engine->GetLastError());
            };
            const auto checkViews = [&](bool expectMover, bool expectStationary) {
                const auto held = gpu.Get(count - 1);
                const auto& views = held->Snapshot->GetViews();
                EXPECT_EQ(views.size(), static_cast<std::size_t>(expectMover) +
                                                static_cast<std::size_t>(expectStationary));
                bool foundMover = false;
                bool foundStationary = false;
                for (const auto& view: views) {
                    const auto first = mover.GetReference().Identity;
                    const auto second = stationary.GetReference().Identity;
                    foundMover |= view.Id.Index == first.Index && view.Id.Generation == first.Generation;
                    foundStationary |= view.Id.Index == second.Index && view.Id.Generation == second.Generation;
                }
                EXPECT_EQ(foundMover, expectMover);
                EXPECT_EQ(foundStationary, expectStationary);
            };
            NEcsSample::RunScenario(
                    *source,
                    [&](NEcs::EntityRef& first, NEcs::EntityRef& second) {
                        mover = first;
                        stationary = second;
                        for (auto* entity: {&first, &second}) {
                            entity->AddComponent<NRenderer::TransformComponent>()
                                    .AddComponent<NRenderer::CameraComponent>();
                        }
                    },
                    [&] {
                        if (count == 1) {
                            mover.DisableComponent<NRenderer::CameraComponent>();
                        } else if (count == 2) {
                            mover.EnableComponent<NRenderer::CameraComponent>();
                        }
                        admit([&](auto& registry) { registry.Activate(handle); });
                        checkViews(count != 2, count != 4);
                        gpu.Complete(count - 1);
                    });
            admit([&](auto& registry) { registry.Activate(handle); });
            checkViews(false, false);
            source.reset();
            scenes.Unload(handle);
            EXPECT_FALSE(scenes.IsRegistered(handle));
            EXPECT_TRUE(Eventually([&] { return lifetime.expired(); }));
            EXPECT_FALSE(mover.IsAlive());
            EXPECT_FALSE(stationary.IsAlive());
            engine->Stop();
            EXPECT_FALSE(engine->GetLastError());
            EXPECT_EQ(engine->GetGpuRecycledFrameCount(), 5U);
        }
    }
}

class GatedSpawnCameraSystem {
public:
    using Access = SpawnCameraSystem::Access;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 1;

    GatedSpawnCameraSystem(std::promise<void>& queued, std::shared_future<void> release)
        : m_queued(queued)
        , m_release(std::move(release)) {
    }

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        context.CreateEntity().AddComponent<NRenderer::TransformComponent>().AddComponent<NRenderer::CameraComponent>();
        m_queued.set_value();
        if (m_release.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
            throw std::runtime_error{"cancelled camera producer was not released"};
        }
    }

private:
    std::promise<void>& m_queued;
    std::shared_future<void> m_release;
};

TEST(SceneRuntime, CancelledSystemCreateIsAbsentFromExtraction) {
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t slots: {1U, 2U, 3U}) {
            SCOPED_TRACE(testing::Message{} << "workers=" << workers << ", slots=" << slots);
            NResources::ResourceManager resources;
            std::promise<void> queued;
            std::future<void> queuedFuture = queued.get_future();
            std::promise<void> release;
            const auto scene = std::make_shared<NScene::Scene>();
            const auto world = std::shared_ptr<NEcs::World>{scene, &scene->GetWorld()};
            const NEcs::Entity initial = scene->CreateEntity()
                                                 .AddComponent<NRenderer::TransformComponent>()
                                                 .AddComponent<NRenderer::CameraComponent>()
                                                 .GetReference()
                                                 .Identity;
            scene->AddSystem<GatedSpawnCameraSystem>(queued, release.get_future().share());
            NCommon::TaskSystem tasks{workers};
            // The completion callback may run while TaskSystem drains after a test timeout.
            auto finished = std::make_shared<std::promise<NEngine::NRuntime::UpdateOutcome>>();
            std::future<NEngine::NRuntime::UpdateOutcome> finishedFuture = finished->get_future();
            const auto completion = std::make_shared<NEngine::NRuntime::UpdateCompletion>(
                    [finished](NEngine::NRuntime::UpdateOutcome outcome) { finished->set_value(std::move(outcome)); });
            NEngine::NRuntime::ScheduleWorldUpdate(world, tasks, completion);
            const bool enqueued = queuedFuture.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
            if (enqueued) {
                completion->RequestStop();
            }
            release.set_value();
            ASSERT_TRUE(enqueued);
            ASSERT_EQ(finishedFuture.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            EXPECT_EQ(finishedFuture.get().Status, NEngine::NRuntime::EUpdateStatus::CANCELLED);
            EXPECT_EQ(world->GetAliveEntityCount(), 1U);
            NEngine::NController::FrameScheduler scheduler{NEngine::EngineConfig{.MaxActiveFrames = slots}};
            const std::optional<NEngine::NController::FrameHandle> frame = scheduler.TryAcquireFrame();
            ASSERT_TRUE(frame);
            scheduler.ArmFrame(*frame);
            scheduler.BeginUpdate(*frame);
            scheduler.EndUpdate(*frame);
            scheduler.SignalDraw(*frame);
            scheduler.BeginFinalize(*frame);
            const NRenderer::RenderWorld& snapshot =
                    NRenderer::NInternal::ExtractRenderWorld(*world, resources, scheduler.GetFrameStorage(*frame));
            ASSERT_EQ(snapshot.GetViews().size(), 1U);
            EXPECT_EQ(snapshot.GetViews().front().Id.Index, initial.Index);
            EXPECT_EQ(snapshot.GetViews().front().Id.Generation, initial.Generation);
            scheduler.CompleteFrame(*frame);
            scheduler.RecycleFrame(*frame);
        }
    }
}

TEST_P(SceneSwitching, DelayedIoSwitchUnloadAndEmptyStateWithThreeActiveSlots) {
    NResources::ResourceManager resources;
    NCommon::TaskSystem ioTasks{GetParam()};
    ReadGate gate;
    NResources::AsyncResourceLoader loader{resources, ioTasks, {}, [&](const auto&, const auto& stop, auto) {
                                               return gate.Read(stop);
                                           }};
    const auto delayed = loader.LoadMesh({"mesh", "delayed"}, "delayed.obj");
    ASSERT_TRUE(Eventually([&] { return gate.Entered.load(); }));
    const auto shared = resources.Request<NResources::MeshData>({"mesh", "shared"});
    const auto bytes = [] {
        const std::string obj = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
        return NResources::DecodeMesh(std::as_bytes(std::span{obj}));
    }();
    resources.PublishReady(resources.BeginLoading(shared), bytes);
    const auto material = resources.Request<NGraphics::Material>({"material", "shared"});
    resources.PublishReady(resources.BeginLoading(material),
                           std::make_shared<NGraphics::Material>(NResources::ResourceIdentity{"pipeline", "test"}));
    NScene::SceneManager scenes;
    const auto makeScene = [&](const char* name) {
        const auto handle = scenes.CreateScene(name);
        auto source = scenes.Acquire(handle);
        source->CreateEntity().AddComponent<NRenderer::TransformComponent>().AddComponent<NRenderer::CameraComponent>();
        for (const auto mesh: {shared, delayed}) {
            source->CreateEntity()
                    .AddComponent<NRenderer::TransformComponent>()
                    .AddComponent<NRenderer::RenderableComponent>(NRenderer::RenderableComponent{mesh, material});
        }
        source->CommitPending();
        return handle;
    };
    const auto firstScene = makeScene("first");
    const auto secondScene = makeScene("second");
    const std::weak_ptr<NScene::Scene> firstLifetime = scenes.Acquire(firstScene);
    GpuConsumer gpu;
    auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
            resources,
            [&](const auto& frame, const auto& publication, const auto& snapshot, const auto& plan) {
                gpu.Consume(frame, publication, snapshot, plan);
            },
            [&] { gpu.Drain(); });
    auto* host = runtime.get();
    auto engine = NEngine::NRuntime::EngineFactory::Create({3, GetParam()}, std::move(runtime));
    engine->Start();
    const auto admit = [&](const auto& publish, std::size_t expected) {
        std::optional<NEngine::FrameKey> frame;
        EXPECT_TRUE(Eventually([&] {
            frame = host->TryBeginFrame(*engine, scenes, publish);
            return frame.has_value();
        }));
        if (!frame) {
            return false;
        }
        EXPECT_TRUE(engine->CompleteUserUpdate(*frame));
        EXPECT_TRUE(engine->Draw());
        return Eventually([&] { return gpu.Count() == expected || engine->GetLastError().has_value(); }) &&
               !engine->GetLastError();
    };
    ASSERT_TRUE(admit([&](auto& registry) { registry.Activate(firstScene); }, 1));
    ASSERT_TRUE(admit([&](auto& registry) { registry.Activate(secondScene); }, 2));
    ASSERT_TRUE(admit([&](auto& registry) { registry.Unload(firstScene); }, 3));
    ASSERT_TRUE(Eventually([&] { return firstLifetime.expired(); }));
    EXPECT_FALSE(scenes.IsRegistered(firstScene));
    EXPECT_TRUE(resources.TryAcquire(shared));
    ASSERT_EQ(gpu.Get(0)->Commands, 1U);
    EXPECT_EQ(gpu.Get(0)->Publication.Scene, firstScene);
    EXPECT_EQ(gpu.Get(1)->Publication.Scene, secondScene);
    ASSERT_EQ(gpu.Get(0)->Snapshot->GetResourceDiagnostics().size(), 1U);
    EXPECT_EQ(gpu.Get(0)->Snapshot->GetResourceDiagnostics()[0].Source.State, NResources::EResourceState::QUEUED);
    bool published = false;
    EXPECT_FALSE(host->TryBeginFrame(*engine, scenes, [&](auto&) { published = true; }));
    EXPECT_FALSE(published);
    // Dedicated I/O is blocked, but every Engine worker has already made forward progress.
    gate.Release();
    ASSERT_TRUE(Eventually([&] {
        loader.PumpUploads();
        return resources.GetState(delayed) == NResources::EResourceState::READY;
    }));
    EXPECT_EQ(gpu.Get(0)->Commands, 1U);
    EXPECT_EQ(gpu.Get(0)->Snapshot->GetResourceDiagnostics()[0].Source.State, NResources::EResourceState::QUEUED);
    gpu.Complete(0);
    ASSERT_TRUE(admit([&](auto& registry) { registry.Activate(secondScene); }, 4));
    EXPECT_EQ(gpu.Get(3)->Commands, 2U);
    gpu.Complete(1);
    ASSERT_TRUE(admit([&](auto& registry) { registry.Unload(secondScene); }, 5));
    EXPECT_FALSE(scenes.GetActiveHandle());
    EXPECT_FALSE(gpu.Get(4)->Publication.Scene);
    EXPECT_EQ(gpu.Get(4)->Commands, 0U);
    EXPECT_TRUE(resources.TryAcquire(shared));
    // An older GPU slot remains a complete immutable scene after both registry entries were unloaded.
    EXPECT_EQ(gpu.Get(2)->Snapshot->GetObjects().size(), 1U);
    EXPECT_EQ(gpu.Get(2)->Publication.Name, "second");
    for (std::size_t i = 0; i < 20; ++i) {
        gpu.Complete(i + 2);
        ASSERT_TRUE(admit(
                [&](auto& registry) {
                    const auto scene = makeScene("replacement");
                    registry.Activate(scene);
                    registry.Unload(scene);
                },
                i + 6));
        EXPECT_EQ(gpu.Get(i + 5)->Commands, 0U);
    }
    engine->Stop();
    EXPECT_FALSE(engine->GetLastError());
    EXPECT_EQ(engine->GetGpuRecycledFrameCount(), 25U);
    loader.Shutdown();
}

TEST(SceneRuntime, SelectedViewAndResourceLeasesSurviveSwitchUntilExactCompletion) {
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t slots: {2U, 3U}) {
            SCOPED_TRACE(testing::Message{} << "workers=" << workers << ", slots=" << slots);
            NResources::ResourceManager resources;
            const auto mesh = resources.Request<NResources::MeshData>({"mesh", "held"});
            const std::string obj = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
            resources.PublishReady(resources.BeginLoading(mesh), NResources::DecodeMesh(std::as_bytes(std::span{obj})));
            const auto material = resources.Request<NGraphics::Material>({"material", "held"});
            resources.PublishReady(
                    resources.BeginLoading(material),
                    std::make_shared<NGraphics::Material>(NResources::ResourceIdentity{"pipeline", "held"}));
            NScene::SceneManager scenes;
            NApplication::ViewRegistry views;
            const NApplication::ViewHandle main = views.GetMainView();
            views.SetFramebufferSize(main, 800, 400);
            const auto makeScene = [&](const char* name, float x) {
                const NScene::SceneHandle scene = scenes.CreateScene(name);
                auto& world = scenes.Acquire(scene)->GetWorld();
                const NEcs::Entity camera = world.CreateEntity();
                world.AddComponent<NRenderer::TransformComponent>(camera).Value.Translation.X = x;
                world.AddComponent<NRenderer::CameraComponent>(camera);
                const NEcs::Entity object = world.CreateEntity();
                world.AddComponent<NRenderer::TransformComponent>(object);
                world.AddComponent<NRenderer::RenderableComponent>(object,
                                                                   NRenderer::RenderableComponent{mesh, material});
                return std::pair{scene, world.GetEntityReference(camera)};
            };
            const auto [firstScene, firstCamera] = makeScene("first", 10.0F);
            const auto [secondScene, secondCamera] = makeScene("second", 20.0F);
            const std::weak_ptr<NScene::Scene> firstLifetime = scenes.Acquire(firstScene);
            views.BindCamera(main, scenes, firstScene, firstCamera);
            GpuConsumer gpu;
            auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
                    resources,
                    [](const auto&, const auto&, const auto&, const auto&) {},
                    [&] { gpu.Drain(); },
                    [&](const NScene::SceneManager& registry) { return views.Capture(main, registry); },
                    [&](const auto& frame,
                        const auto& publication,
                        const auto& world,
                        const auto& plan,
                        const NApplication::ViewSnapshot& view) {
                        gpu.Consume(frame, publication, world, plan, &view);
                    });
            auto* host = runtime.get();
            auto engine = NEngine::NRuntime::EngineFactory::Create({slots, workers}, std::move(runtime));
            engine->Start();
            const auto admit = [&](const auto& publish, std::size_t count) {
                const auto frame = host->TryBeginFrame(*engine, scenes, publish);
                EXPECT_TRUE(frame);
                if (!frame) {
                    return false;
                }
                EXPECT_TRUE(engine->CompleteUserUpdate(*frame));
                EXPECT_TRUE(engine->Draw());
                return Eventually([&] { return gpu.Count() == count || engine->GetLastError().has_value(); }) &&
                       !engine->GetLastError();
            };
            ASSERT_TRUE(admit([&](auto& registry) { registry.Activate(firstScene); }, 1));
            ASSERT_TRUE(admit(
                    [&](auto& registry) {
                        registry.Activate(secondScene);
                        views.SetCameraBinding(main, secondScene, secondCamera);
                        registry.Unload(firstScene);
                    },
                    2));
            if (slots == 3) {
                ASSERT_TRUE(admit([](auto&) {}, 3));
            }
            const std::shared_ptr<HeldFrame> first = gpu.Get(0);
            const std::shared_ptr<HeldFrame> second = gpu.Get(1);
            ASSERT_TRUE(first->View);
            ASSERT_TRUE(second->View);
            ASSERT_TRUE(first->View->GetCamera());
            ASSERT_TRUE(second->View->GetCamera());
            EXPECT_EQ(first->View->GetFrame(), first->Snapshot->GetFrame());
            EXPECT_EQ(second->View->GetFrame(), second->Snapshot->GetFrame());
            EXPECT_EQ(first->View->GetCameraIdentity(), firstCamera);
            EXPECT_EQ(second->View->GetCameraIdentity(), secondCamera);
            EXPECT_FLOAT_EQ(first->View->GetCamera()->WorldTransform.Translation.X, 10.0F);
            EXPECT_FLOAT_EQ(second->View->GetCamera()->WorldTransform.Translation.X, 20.0F);
            EXPECT_FLOAT_EQ(first->View->GetCamera()->Projection.AspectRatio, 2.0F);
            ASSERT_EQ(first->Snapshot->GetObjects().size(), 1U);
            EXPECT_TRUE(first->Snapshot->GetObjects()[0].Mesh.IsValid());
            EXPECT_TRUE(first->Snapshot->GetObjects()[0].Material.IsValid());
            EXPECT_TRUE(firstLifetime.expired());
            EXPECT_EQ(engine->GetGpuRecycledFrameCount(), 0U);
            EXPECT_FALSE(host->TryBeginFrame(*engine, scenes));
            gpu.Complete(0);
            std::optional<NEngine::FrameKey> released;
            ASSERT_TRUE(Eventually([&] {
                released = host->TryBeginFrame(*engine, scenes);
                return released.has_value();
            }));
            EXPECT_EQ(engine->GetGpuRecycledFrameCount(), 1U);
            ASSERT_TRUE(released);
            EXPECT_TRUE(host->AbortFrame(*engine, *released));
            engine->Stop();
            EXPECT_FALSE(engine->GetLastError());
        }
    }
}

TEST(SceneRuntime, RejectsForeignThreadAndUnboundFrames) {
    NResources::ResourceManager resources;
    NScene::SceneManager scenes;
    auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
            resources,
            [](const auto&, const auto&, const auto&, const auto&) {});
    auto* host = runtime.get();
    auto engine = NEngine::NRuntime::EngineFactory::Create({2, 1}, std::move(runtime));
    engine->Start();
    std::thread foreign{[&] { EXPECT_ANY_THROW((void)host->TryBeginFrame(*engine, scenes)); }};
    foreign.join();
    ASSERT_TRUE(engine->Update());
    ASSERT_TRUE(Eventually([&] { return engine->GetLastError().has_value(); }));
    engine->Stop();
}

TEST(SceneRuntime, PublicationWaitsForPreviousWorldUpdate) {
    NResources::ResourceManager resources;
    NScene::SceneManager scenes;
    const auto scene = scenes.CreateScene("updating");
    std::atomic_bool entered = false;
    std::promise<void> release;
    const auto released = release.get_future().share();
    scenes.Acquire(scene)->GetWorld().RegisterSystem(
            {},
            [&](NEcs::World&) {
                entered = true;
                EXPECT_EQ(released.wait_for(std::chrono::seconds{3}), std::future_status::ready);
            },
            NEcs::SystemSchedule{.Id = 1});
    GpuConsumer gpu;
    auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
            resources,
            [&](const auto& frame, const auto& publication, const auto& snapshot, const auto& plan) {
                gpu.Consume(frame, publication, snapshot, plan);
            },
            [&] { gpu.Drain(); });
    auto* host = runtime.get();
    auto engine = NEngine::NRuntime::EngineFactory::Create({3, 1}, std::move(runtime));
    engine->Start();
    const auto first = host->TryBeginFrame(*engine, scenes, [&](auto& registry) { registry.Activate(scene); });
    ASSERT_TRUE(first);
    ASSERT_TRUE(engine->CompleteUserUpdate(*first));
    ASSERT_TRUE(engine->Draw());
    ASSERT_TRUE(Eventually([&] { return entered.load(); }));
    bool published = false;
    for (int i = 0; i < 100; ++i) {
        EXPECT_FALSE(host->TryBeginFrame(*engine, scenes, [&](auto&) { published = true; }));
    }
    EXPECT_FALSE(published);
    release.set_value();
    ASSERT_TRUE(Eventually([&] { return gpu.Count() == 1; }));
    std::optional<NEngine::FrameKey> second;
    ASSERT_TRUE(Eventually([&] {
        second = host->TryBeginFrame(*engine, scenes, [&](auto& registry) { registry.Unload(scene); });
        return second.has_value();
    }));
    ASSERT_TRUE(engine->CompleteUserUpdate(*second));
    ASSERT_TRUE(engine->Draw());
    ASSERT_TRUE(Eventually([&] { return gpu.Count() == 2; }));
    EXPECT_EQ(gpu.Get(0)->Publication.Scene, scene);
    EXPECT_FALSE(gpu.Get(1)->Publication.Scene);
    engine->Stop();
    EXPECT_FALSE(engine->GetLastError());
}

TEST(SceneRuntime, ThrowingPublicationAbortsReservationAndStopDrainsBoundScene) {
    NResources::ResourceManager resources;
    NScene::SceneManager scenes;
    auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
            resources,
            [](const auto&, const auto&, const auto&, const auto&) {});
    auto* host = runtime.get();
    auto engine = NEngine::NRuntime::EngineFactory::Create({2, 1}, std::move(runtime));
    engine->Start();
    EXPECT_THROW((void)host->TryBeginFrame(*engine, scenes, [](auto&) { throw std::runtime_error{"publish"}; }),
                 std::runtime_error);
    const auto scene = scenes.CreateScene("retained");
    scenes.Activate(scene);
    const std::weak_ptr<NScene::Scene> lifetime = scenes.Acquire(scene);
    ASSERT_TRUE(host->TryBeginFrame(*engine, scenes));
    scenes.Unload(scene);
    EXPECT_FALSE(lifetime.expired());
    engine->Stop();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_FALSE(engine->GetLastError());
}

TEST(SceneRuntime, IncrementalExtractionRetiresBeforeNextUpdateWhileDrawAndStopOverlap) {
    for (const std::size_t workers: {2U, 4U}) {
        for (const std::size_t slots: {2U, 3U}) {
            NResources::ResourceManager resources;
            const auto mesh = resources.Request<NResources::MeshData>({"mesh", "overlap"});
            resources.PublishReady(resources.BeginLoading(mesh), std::make_shared<NResources::MeshData>());
            const auto material = resources.Request<NGraphics::Material>({"material", "overlap"});
            resources.PublishReady(
                    resources.BeginLoading(material),
                    std::make_shared<NGraphics::Material>(NResources::ResourceIdentity{"pipeline", "overlap"}));
            NScene::SceneManager scenes;
            const auto scene = scenes.CreateScene("overlap");
            scenes.Activate(scene);
            auto source = scenes.Acquire(scene);
            source->CreateEntity()
                    .AddComponent<NRenderer::TransformComponent>()
                    .AddComponent<NRenderer::CameraComponent>();
            auto object = source->CreateEntity()
                                  .AddComponent<NRenderer::TransformComponent>()
                                  .AddComponent<NRenderer::RenderableComponent>(
                                          NRenderer::RenderableComponent{.Mesh = mesh, .Material = material});
            source->CommitPending();
            std::binary_semaphore releaseDraw{0};
            std::promise<void> firstEntered;
            std::promise<void> secondEntered;
            auto firstReady = firstEntered.get_future();
            auto secondReady = secondEntered.get_future();
            std::atomic_uint draws = 0;
            const NRenderer::RenderWorld* first = nullptr;
            const NRenderer::RenderWorld* second = nullptr;
            auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
                    resources,
                    [&](const auto&, const auto&, const NRenderer::RenderWorld& snapshot, const auto&) {
                        if (draws.fetch_add(1) == 0) {
                            first = &snapshot;
                            firstEntered.set_value();
                            releaseDraw.acquire();
                        } else {
                            second = &snapshot;
                            secondEntered.set_value();
                        }
                    });
            auto* host = runtime.get();
            auto engine = NEngine::NRuntime::EngineFactory::Create({slots, workers}, std::move(runtime));
            struct ReleaseGuard {
                std::binary_semaphore& Gate;
                bool Released = false;
                ~ReleaseGuard() {
                    if (!Released) {
                        Gate.release();
                    }
                }
            } guard{releaseDraw};
            engine->Start();
            const auto admit = [&](float x) {
                std::optional<NEngine::FrameKey> frame;
                if (!Eventually([&] {
                        frame = host->TryBeginFrame(*engine, scenes, [&](auto&) {
                            object.GetComponent<NRenderer::TransformComponent>().Value.Translation.X = x;
                        });
                        return frame.has_value();
                    })) {
                    return false;
                }
                return engine->CompleteUserUpdate(*frame) && engine->Draw();
            };
            ASSERT_TRUE(admit(1));
            ASSERT_EQ(firstReady.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            // Frame N Draw remains executing while frame N+1 mutates and extracts the same World/cache.
            ASSERT_TRUE(admit(2));
            ASSERT_EQ(secondReady.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            ASSERT_NE(first, nullptr);
            ASSERT_NE(second, nullptr);
            EXPECT_FLOAT_EQ((*first->GetObjects()[0].ResolvedWorldTransform)(0, 3), 1);
            EXPECT_FLOAT_EQ((*second->GetObjects()[0].ResolvedWorldTransform)(0, 3), 2);
            EXPECT_EQ(second->GetDelta().PreviousFrame, first->GetFrame());
            EXPECT_FALSE(engine->GetLastError());
            auto stopped = std::async(std::launch::async, [&] { engine->Stop(); });
            EXPECT_TRUE(Eventually([&] { return engine->GetState() == NEngine::EEngineState::STOPPING; }));
            EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds{5}), std::future_status::timeout);
            releaseDraw.release();
            guard.Released = true;
            ASSERT_EQ(stopped.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            stopped.get();
            EXPECT_FALSE(engine->GetLastError());
        }
    }
}

class HeldIncrementalRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    NResources::ResourceManager Resources;
    NEcs::World World;
    NRenderer::NInternal::IncrementalExtraction Cache;
    NCommon::TaskSystem* Tasks = nullptr;
    std::promise<void> Entered;
    std::binary_semaphore Release{0};
    bool Drained = false;

    void Update(const NEngine::NRuntime::FrameContext&) override {
    }
    void ScheduleUpdate(const NEngine::NRuntime::FrameContext&,
                        NCommon::TaskSystem& tasks,
                        std::shared_ptr<NEngine::NRuntime::UpdateCompletion> completion) override {
        Tasks = &tasks;
        completion->Finish();
    }
    NCommon::TaskHandle ScheduleExtract(const NEngine::NRuntime::FrameContext& frame,
                                        NCommon::TaskContext& task) override {
        return Cache.Schedule(World, Resources, frame.GetStorage(), *Tasks, task, [&](const auto&) {
            Entered.set_value();
            Release.acquire();
        });
    }
    void Draw(const NEngine::NRuntime::FrameContext&) override {
    }
    void Drain() noexcept override {
        Cache.Reset();
        Drained = true;
    }
};

TEST(SceneRuntime, StopDrainsRunningIncrementalPublicationBeforeNoexceptReset) {
    for (const std::size_t workers: {1U, 4U}) {
        for (const std::size_t slots: {2U, 3U}) {
            auto runtime = std::make_unique<HeldIncrementalRuntime>();
            auto& observed = *runtime;
            auto entered = observed.Entered.get_future();
            auto engine = NEngine::NRuntime::EngineFactory::Create({slots, workers}, std::move(runtime));
            struct ReleaseGuard {
                HeldIncrementalRuntime& Runtime;
                bool Released = false;
                ~ReleaseGuard() {
                    if (!Released) {
                        Runtime.Release.release();
                    }
                }
            } guard{observed};
            engine->Start();
            ASSERT_TRUE(engine->Update());
            ASSERT_TRUE(engine->Draw());
            ASSERT_EQ(entered.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            EXPECT_FALSE(engine->TryBeginFrame());
            auto stopped = std::async(std::launch::async, [&] { engine->Stop(); });
            EXPECT_TRUE(Eventually([&] { return engine->GetState() == NEngine::EEngineState::STOPPING; }));
            EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds{5}), std::future_status::timeout);
            observed.Release.release();
            guard.Released = true;
            ASSERT_EQ(stopped.wait_for(std::chrono::seconds{5}), std::future_status::ready);
            stopped.get();
            EXPECT_TRUE(observed.Drained);
            EXPECT_FALSE(engine->GetLastError());
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Workers, SceneSwitching, testing::Values(1U, 4U));

} // namespace

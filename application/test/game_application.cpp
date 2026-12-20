#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <application/application.h>
#include <application/runtime/application_access.h>
#include <application/runtime/frame_loop.h>
#include <application/runtime/game_output.h>
#include <application/runtime/scene_runtime.h>
#include <graphics/backend/completion_access.h>
#include <gtest/gtest.h>
#include <renderer/render_components.h>
#include <tests/common/test_error.h>
#include <window/engine/engine.h>
#include <window/engine/factory.h>

namespace {

struct State {
    const std::thread::id Owner = std::this_thread::get_id();
    bool Close = false;
    bool CanRestart = true;
    bool WindowLive = false;
    bool Completed = true;
    bool OutputActive = false;
    bool Suspended = false;
    bool FailServiceStart = false;
    bool FailSubmit = false;
    bool StopInUpdate = false;
    bool StopInPostUpdate = false;
    bool CheckMotion = true;
    NWindow::WindowSize Size{160, 120};
    int WindowDestroyed = 0;
    int Created = 0;
    int Starts = 0;
    int Stops = 0;
    int Destroyed = 0;
    int FailStarts = 0;
    int NotReady = 0;
    std::size_t ConfigFrames = 0;
    std::vector<NRenderer::RenderFrameIdentity> Frames;
    std::vector<std::uint64_t> WorldIds;
    std::vector<std::size_t> Views;
    std::vector<std::optional<NRenderer::RenderView>> Selected;
    std::function<void()> Events;
    std::function<void()> OnSubmit;
    std::function<void()> OnCompletionQuery;
};
thread_local State* g_state = nullptr;

class TestWindow final: public NWindow::NEngine::IWindowEngine {
public:
    explicit TestWindow(State& state)
        : m_state(state) {
        m_state.WindowLive = true;
    }
    ~TestWindow() override {
        m_state.WindowLive = false;
        ++m_state.WindowDestroyed;
    }
    void AttachEventSink(NWindow::NEngine::IWindowEventSink&) override {
    }
    void SetTitle(std::string_view) override {
    }
    void SetSize(NWindow::WindowSize size) override {
        m_state.Size = size;
    }
    [[nodiscard]] NWindow::WindowSize GetSize() const override {
        return m_state.Size;
    }
    [[nodiscard]] NWindow::WindowSize GetFramebufferSize() const override {
        return m_state.Size;
    }
    [[nodiscard]] bool ShouldClose() const override {
        return m_state.Close;
    }
    void RequestClose() override {
        m_state.Close = true;
    }
    [[nodiscard]] bool ResetCloseRequest() override {
        EXPECT_EQ(std::this_thread::get_id(), m_state.Owner);
        if (!m_state.CanRestart) {
            return false;
        }
        m_state.Close = false;
        return true;
    }
    void ProcessEvents() override {
        if (m_state.Events) {
            m_state.Events();
        }
    }

private:
    State& m_state;
};

class TestOutput final: public NApplication::NRuntime::IGameOutput {
public:
    explicit TestOutput(State& state)
        : m_state(state) {
        ++state.Created;
    }
    ~TestOutput() override {
        EXPECT_TRUE(m_state.WindowLive);
        EXPECT_FALSE(m_state.OutputActive);
        ++m_state.Destroyed;
    }
    void Start() override {
        EXPECT_EQ(std::this_thread::get_id(), m_state.Owner);
        if (m_state.FailStarts > 0) {
            --m_state.FailStarts;
            throw std::runtime_error{"output startup"};
        }
        ++m_state.Starts;
        m_state.OutputActive = true;
        m_next = 0;
    }
    void SetPresentationSize(int width, int height) override {
        EXPECT_EQ(std::this_thread::get_id(), m_state.Owner);
        m_state.Suspended = width <= 0 || height <= 0;
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan) override {
        EXPECT_EQ(std::this_thread::get_id(), m_state.Owner);
        EXPECT_FALSE(NCommon::TaskSystem::IsCurrentThreadWorker());
        EXPECT_EQ(plan.GetFrame(), world.GetFrame());
        EXPECT_EQ(plan.GetFrame().ApplicationFrameIndex, m_next);
        EXPECT_EQ(plan.GetFrame().FrameSlotIndex, m_next % m_state.ConfigFrames);
        if (m_state.Suspended) {
            return {.Status = NGraphics::EFrameSubmissionStatus::SUSPENDED, .Completion = {}};
        }
        if (m_state.NotReady > 0) {
            --m_state.NotReady;
            return {.Status = NGraphics::EFrameSubmissionStatus::NOT_READY, .Completion = {}};
        }
        if (m_state.OnSubmit) {
            m_state.OnSubmit();
        }
        if (m_state.FailSubmit) {
            throw std::runtime_error{"graph submit failed"};
        }
        if (m_state.CheckMotion) {
            for (const auto& view: world.GetViews()) {
                EXPECT_FLOAT_EQ(view.WorldTransform.Translation.X, static_cast<float>(m_next + 2));
            }
        }
        m_state.Frames.push_back(plan.GetFrame());
        m_state.WorldIds.push_back(world.GetDelta().WorldId);
        m_state.Views.push_back(world.GetViews().size());
        return {.Status = NGraphics::EFrameSubmissionStatus::PRESENTED,
                .Completion = NGraphics::CompletionSet{NGraphics::NBackend::CompletionAccess::Make(1, ++m_next)}};
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan,
                                                  const NRenderer::ViewSelection& view) override {
        EXPECT_EQ(view.GetFrame(), world.GetFrame());
        m_state.Selected.push_back(view.GetCamera());
        return TrySubmit(world, plan);
    }
    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(const NGraphics::CompletionSet&) const override {
        EXPECT_EQ(std::this_thread::get_id(), m_state.Owner);
        if (m_state.OnCompletionQuery) {
            m_state.OnCompletionQuery();
        }
        return m_state.Completed ? NGraphics::ECompletionStatus::SUCCEEDED : NGraphics::ECompletionStatus::PENDING;
    }

    [[nodiscard]] NGraphics::ESubmissionDrainStatus DrainSubmissions(const NGraphics::CompletionSet&) override {
        return NGraphics::ESubmissionDrainStatus::UNCONFIRMED;
    }
    void Stop() noexcept override {
        EXPECT_EQ(std::this_thread::get_id(), m_state.Owner);
        if (m_state.OutputActive) {
            ++m_state.Stops;
            m_state.OutputActive = false;
        }
    }

private:
    State& m_state;
    std::uint64_t m_next = 0;
};

std::unique_ptr<NWindow::NEngine::IWindowEngine> WindowFactory(const NWindow::WindowConfig&) {
    return std::make_unique<TestWindow>(*g_state);
}
std::unique_ptr<NApplication::NRuntime::IGameOutput> OutputFactory(NWindow::Window&,
                                                                   const NGraphics::PresentationConfig& config) {
    g_state->ConfigFrames = config.MaxActiveFrames;
    return std::make_unique<TestOutput>(*g_state);
}

struct ProbeService {
    explicit ProbeService(State& state)
        : Output(state) {
    }
    ~ProbeService() {
        EXPECT_TRUE(Output.WindowLive);
    }
    void Start(const NApplication::ServiceContext& context) {
        EXPECT_EQ(std::this_thread::get_id(), Output.Owner);
        EXPECT_NE(context.Services.TryGet<NScene::SceneManager>(), nullptr);
        if (Output.FailServiceStart) {
            throw std::runtime_error{"service startup"};
        }
        ++Starts;
    }
    void Stop() {
        EXPECT_EQ(std::this_thread::get_id(), Output.Owner);
        EXPECT_FALSE(Output.OutputActive);
        ++Stops;
    }
    State& Output;
    int Starts = 0;
    int Stops = 0;
};

NCommon::UserTask<int> ReadyUserTask() {
    co_return 7;
}

class GameApp final: public NApplication::Application {
public:
    GameApp(const NApplication::ApplicationConfig& config, State& state, bool camera = false)
        : Application(config)
        , m_state(state) {
        Probe = &GetServices().Register<ProbeService, NScene::SceneManager>(state);
        EXPECT_FALSE(GetScenes().GetActiveHandle());
        if (camera) {
            const auto scene = GetScenes().CreateScene("manual");
            Source = GetScenes().Acquire(scene);
            auto& world = Source->GetWorld();
            Camera = world.CreateEntity();
            world.AddComponent<NRenderer::TransformComponent>(Camera);
            world.AddComponent<NRenderer::CameraComponent>(Camera);
            GetScenes().Activate(scene);
            BindCamera(GetMainWindowView(), scene, world.GetEntityReference(Camera));
            world.RegisterSystem({}, [this](NEcs::World&) { ++Systems; }, NEcs::SystemSchedule{.Id = 1});
        }
    }
    ProbeService* Probe = nullptr;
    std::shared_ptr<NScene::Scene> Source;
    NEcs::Entity Camera;
    std::atomic<int> Updates = 0;
    std::atomic<int> Posts = 0;
    std::atomic<int> Systems = 0;
    int Closes = 0;

    [[nodiscard]] NCommon::Job<int> StartUserJob(std::function<int()> function) {
        return RunAsync(std::move(function));
    }

    [[nodiscard]] NCommon::Job<int> StartUserTask() {
        return Spawn(ReadyUserTask());
    }

    void DispatchMain(std::function<void()> function) {
        RunOnMainThread(std::move(function));
    }

private:
    void OnClose() override {
        ++Closes;
    }
    void OnUpdate() override {
        EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
        const int update = ++Updates;
        if (m_state.StopInUpdate) {
            RequestShutdown();
        }
        if (Source) {
            Source->GetWorld().GetComponent<NRenderer::TransformComponent>(Camera).Value.Translation.X =
                    static_cast<float>(update);
        }
    }
    void OnPostUpdate() override {
        EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
        if (m_state.StopInPostUpdate) {
            RequestShutdown();
        }
        if (Source) {
            Source->GetWorld().GetComponent<NRenderer::TransformComponent>(Camera).Value.Translation.X += 1;
        }
        ++Posts;
    }

private:
    State& m_state;
};

class CountingEngineFactory final: public NApplication::NRuntime::IEngineFactory {
public:
    [[nodiscard]] std::unique_ptr<NEngine::Engine> Create(NEngine::EngineConfig config) override {
        return std::make_unique<NEngine::Engine>(config);
    }

    [[nodiscard]] std::optional<NEngine::FrameKey> TryBeginFrame(NEngine::Engine& engine) override {
        ++Admissions;
        return engine.TryBeginFrame();
    }

    int Admissions = 0;
};

class StopAtFrameCheckpoint final: public NApplication::NRuntime::IFrameLoopCallbacks {
public:
    StopAtFrameCheckpoint(std::mutex& admissionMutex, std::atomic_bool& stopRequested)
        : m_admissionMutex(admissionMutex)
        , m_stopRequested(stopRequested) {
    }

    void OnUpdate() override {
        ++Updates;
    }

    void OnPostUpdate() override {
    }

    [[nodiscard]] bool IsShutdownRequested() const override {
        if (m_checks++ == 0) {
            std::lock_guard lock{m_admissionMutex};
            m_stopRequested.store(true);
            return false;
        }
        return m_stopRequested.load();
    }

    int Updates = 0;

private:
    std::mutex& m_admissionMutex;
    std::atomic_bool& m_stopRequested;
    mutable int m_checks = 0;
};

NApplication::ApplicationConfig Config(std::size_t workers = 1, std::size_t slots = 2) {
    return {.Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
            .MaxActiveFrames = slots,
            .WorkerCount = workers,
            .Presentation = NGraphics::PresentationConfig{.MaxActiveFrames = 99},
            .Game = NApplication::GameConfig{}};
}

class GameApplication: public testing::Test {
protected:
    void SetUp() override {
        g_state = &Output;
        NWindow::NEngine::SetWindowEngineFactoryForTests(&WindowFactory);
        NApplication::NRuntime::SetGameOutputFactoryForTests(&OutputFactory);
    }
    void TearDown() override {
        NApplication::NRuntime::SetGameOutputFactoryForTests(nullptr);
        NWindow::NEngine::SetWindowEngineFactoryForTests(nullptr);
        g_state = nullptr;
    }
    void CloseAfter(GameApp& app, std::size_t frames) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        Output.Events = [this, &app, frames, deadline] {
            if (Output.Frames.size() >= frames) {
                app.RequestShutdown();
            }
            if (std::chrono::steady_clock::now() > deadline) {
                throw std::runtime_error{"game smoke timeout"};
            }
        };
    }
    State Output;
};

TEST_F(GameApplication, EmptyAndInactiveScenesDoNotCreateOrActivateImplicitScene) {
    GameApp app{Config(), Output};
    const auto scene = app.GetScenes().CreateScene("inactive");
    CloseAfter(app, 4);
    app.Run();
    EXPECT_FALSE(app.GetScenes().GetActiveHandle());
    EXPECT_TRUE(app.GetScenes().IsRegistered(scene));
    ASSERT_GE(Output.Views.size(), 4U);
    for (auto views: Output.Views) {
        EXPECT_EQ(views, 0U);
    }
    EXPECT_EQ(app.Probe->Starts, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
    EXPECT_EQ(app.GetServices().GetState(), NApplication::EServiceState::STOPPED);
}

TEST_F(GameApplication, RequestedSceneAndCameraSwitchPublishesImmutableFrames) {
    Output.CheckMotion = false;
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t slots: {1U, 2U, 3U}) {
            SCOPED_TRACE(testing::Message{} << "workers=" << workers << ", slots=" << slots);
            Output.Frames.clear();
            Output.Selected.clear();
            Output.Views.clear();
            Output.Close = false;
            NApplication::Application app{Config(workers, slots)};
            const NScene::SceneHandle first = app.GetScenes().CreateScene("first");
            const NScene::SceneHandle second = app.GetScenes().CreateScene("second");
            const auto addCamera = [&](NScene::SceneHandle scene, float x) {
                auto source = app.GetScenes().Acquire(scene);
                auto& world = source->GetWorld();
                const NEcs::Entity entity = world.CreateEntity();
                world.AddComponent<NRenderer::TransformComponent>(entity).Value.Translation.X = x;
                world.AddComponent<NRenderer::CameraComponent>(entity).Projection.AspectRatio = 7.0F;
                return world.GetEntityReference(entity);
            };
            const NEcs::EntityReference firstCamera = addCamera(first, 10.0F);
            const NEcs::EntityReference secondCamera = addCamera(second, 20.0F);
            const NApplication::ViewHandle view = app.GetMainWindowView();
            app.GetScenes().Activate(first);
            app.BindCamera(view, first, firstCamera);
            std::weak_ptr<NScene::Scene> retired = app.GetScenes().Acquire(second);
            int stage = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            Output.Events = [&] {
                if (stage == 0 && !Output.Selected.empty() && Output.Selected.back()) {
                    EXPECT_THROW(app.GetScenes().Deactivate(), NCommon::Exception);
                    app.RequestSceneActivation(second);
                    app.RequestCameraBinding(view, second, secondCamera);
                    stage = 1;
                } else if (stage == 1 && !Output.Selected.empty() && Output.Selected.back() &&
                           Output.Selected.back()->WorldTransform.Translation.X == 20.0F) {
                    app.RequestSceneUnload(second);
                    stage = 2;
                } else if (stage == 2 && !Output.Selected.empty() && !Output.Selected.back()) {
                    app.RequestShutdown();
                    stage = 3;
                }
                if (std::chrono::steady_clock::now() > deadline) {
                    throw std::runtime_error{"scene publication timeout"};
                }
            };
            app.Run();
            ASSERT_EQ(stage, 3);
            ASSERT_FALSE(Output.Selected.empty());
            EXPECT_FLOAT_EQ(Output.Selected.front()->WorldTransform.Translation.X, 10.0F);
            EXPECT_FLOAT_EQ(Output.Selected.front()->Projection.AspectRatio, 160.0F / 120.0F);
            EXPECT_TRUE(retired.expired());
            EXPECT_FALSE(app.GetScenes().GetActiveHandle());
            EXPECT_GE(app.GetFrameDiagnostics().ClearOnly, 1U);
            EXPECT_EQ(app.GetFrameDiagnostics().LastViewDiagnostic, NApplication::EViewDiagnostic::STALE_SCENE);
        }
    }
}

TEST_F(GameApplication, NonOwnerCanQueueActivationBeforeFirstFrame) {
    Output.CheckMotion = false;
    NApplication::Application app{Config(1, 1)};
    const NScene::SceneHandle scene = app.GetScenes().CreateScene("queued");
    auto source = app.GetScenes().Acquire(scene);
    auto& world = source->GetWorld();
    const NEcs::Entity camera = world.CreateEntity();
    world.AddComponent<NRenderer::TransformComponent>(camera);
    world.AddComponent<NRenderer::CameraComponent>(camera);
    const NEcs::EntityReference identity = world.GetEntityReference(camera);
    const NApplication::ViewHandle view = app.GetMainWindowView();
    std::thread requester{[&] {
        app.RequestSceneActivation(scene);
        app.RequestCameraBinding(view, scene, identity);
    }};
    requester.join();
    EXPECT_FALSE(app.GetScenes().GetActiveHandle());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    Output.Events = [&] {
        if (!Output.Selected.empty() && Output.Selected.back()) {
            app.RequestShutdown();
        }
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error{"queued activation timeout"};
        }
    };
    app.Run();
    ASSERT_FALSE(Output.Selected.empty());
    EXPECT_TRUE(Output.Selected.front());
    EXPECT_EQ(app.GetScenes().GetActiveHandle(), scene);
}

TEST_F(GameApplication, PendingTypedCameraBindsBeforeInitialCommit) {
    Output.CheckMotion = false;
    NApplication::Application app{Config(1, 1)};
    const NScene::SceneHandle scene = app.GetScenes().CreateScene("pending-camera");
    auto source = app.GetScenes().Acquire(scene);
    NEcs::EntityRef camera = source->CreateEntity();
    camera.AddComponent<NRenderer::TransformComponent>();
    camera.AddComponent<NRenderer::CameraComponent>();
    ASSERT_TRUE(camera.IsPending());
    app.BindCamera(app.GetMainWindowView(), scene, camera.GetReference());
    app.GetScenes().Activate(scene);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    Output.Events = [&] {
        if (!Output.Selected.empty() && Output.Selected.back()) {
            app.RequestShutdown();
        }
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error{"pending camera timeout"};
        }
    };
    app.Run();
    ASSERT_FALSE(Output.Selected.empty());
    EXPECT_TRUE(Output.Selected.front());
    EXPECT_FALSE(camera.IsPending());
}

class ReentrantUnloadScene final: public NScene::Scene {
public:
    ReentrantUnloadScene(NApplication::Application& application, NScene::SceneHandle next)
        : m_application(application)
        , m_next(next) {
    }
    ~ReentrantUnloadScene() override {
        m_application.RequestSceneActivation(m_next);
    }

private:
    NApplication::Application& m_application;
    NScene::SceneHandle m_next;
};

TEST_F(GameApplication, ReentrantUnloadRequestWaitsForNextFrame) {
    Output.CheckMotion = false;
    NApplication::Application app{Config(1, 2)};
    const NScene::SceneHandle next = app.GetScenes().CreateScene("next");
    auto& nextEcs = app.GetScenes().Acquire(next)->GetWorld();
    const std::uint64_t nextWorld = nextEcs.GetEntityReference(nextEcs.CreateEntity()).WorldId;
    const NScene::SceneHandle retiring =
            app.GetScenes().RegisterScene(std::make_unique<ReentrantUnloadScene>(app, next));
    app.RequestSceneActivation(retiring);
    app.RequestSceneUnload(retiring);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    Output.Events = [&] {
        if (Output.Frames.size() >= 2) {
            app.RequestShutdown();
        }
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error{"reentrant scene request deadlocked"};
        }
    };
    app.Run();
    ASSERT_GE(Output.WorldIds.size(), 2U);
    EXPECT_NE(Output.WorldIds[0], nextWorld);
    EXPECT_EQ(Output.WorldIds[1], nextWorld);
    EXPECT_EQ(app.GetScenes().GetActiveHandle(), next);
    EXPECT_FALSE(app.GetScenes().IsRegistered(retiring));
}

TEST_F(GameApplication, MatrixUsesOneFrameBoundAndJoinsSceneWorkersBeforeOwnerOutput) {
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t slots: {1U, 2U, 3U}) {
            SCOPED_TRACE(testing::Message() << workers << " workers / " << slots << " slots");
            Output.Close = false;
            Output.Completed = false;
            Output.Frames.clear();
            Output.Views.clear();
            Output.NotReady = 3;
            GameApp app{Config(workers, slots), Output, true};
            int blocked = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            Output.Events = [&] {
                if (Output.Frames.size() == slots && !Output.Completed) {
                    EXPECT_EQ(app.Updates.load(), slots);
                    EXPECT_EQ(app.Posts.load(), slots);
                    if (++blocked == 8) {
                        Output.Completed = true;
                    }
                }
                if (Output.Frames.size() >= slots + 3) {
                    app.RequestShutdown();
                }
                if (std::chrono::steady_clock::now() > deadline) {
                    throw std::runtime_error{"bounded game pipeline timeout"};
                }
            };
            app.Run();
            EXPECT_EQ(Output.ConfigFrames, slots);
            EXPECT_EQ(blocked, 8);
            EXPECT_GE(app.Systems.load(), static_cast<int>(slots + 3));
            for (auto views: Output.Views) {
                EXPECT_EQ(views, 1U);
            }
            const auto diagnostics = app.GetFrameDiagnostics();
            EXPECT_EQ(diagnostics.Submitted, diagnostics.Completed);
            EXPECT_EQ(diagnostics.Completed, diagnostics.Recycled);
            Output.Events = {};
        }
    }
}

TEST_F(GameApplication, ServicesAndPublicReferencesRemainStableAcrossValidRuns) {
    GameApp app{Config(), Output};
    auto* scenes = &app.GetScenes();
    auto* resources = &app.GetResources();
    auto* services = &app.GetServices();
    const auto view = app.GetMainWindowView();
    const auto observed = services->Observe<ProbeService>();
    for (int run = 0; run < 2; ++run) {
        const auto before = app.Updates.load();
        CloseAfter(app, Output.Frames.size() + 3);
        app.Run();
        EXPECT_GT(app.Updates.load(), before);
        EXPECT_EQ(app.Closes, run + 1);
        EXPECT_EQ(scenes, &app.GetScenes());
        EXPECT_EQ(resources, &app.GetResources());
        EXPECT_EQ(services, &app.GetServices());
        EXPECT_EQ(view, app.GetMainWindowView());
        EXPECT_EQ(observed.TryGet(), app.Probe);
        EXPECT_EQ(app.Probe->Starts, run + 1);
        EXPECT_EQ(app.Probe->Stops, run + 1);
        EXPECT_EQ(Output.Starts, run + 1);
        EXPECT_EQ(Output.Stops, run + 1);
    }
}

TEST_F(GameApplication, UnsupportedWindowRestartDoesNotStartServicesOrAdmitFrames) {
    GameApp app{Config(), Output};
    CloseAfter(app, 3);
    app.Run();
    const auto updates = app.Updates.load();
    Output.CanRestart = false;
    NTest::ExpectError(NCommon::EError::UNSUPPORTED, [&] { app.Run(); });
    EXPECT_TRUE(Output.Close);
    EXPECT_EQ(app.Updates.load(), updates);
    EXPECT_EQ(app.Probe->Starts, 1);
    EXPECT_EQ(app.Closes, 1);
    Output.CanRestart = true;
    CloseAfter(app, Output.Frames.size() + 3);
    app.Run();
    EXPECT_GT(app.Updates.load(), updates);
    EXPECT_EQ(app.Probe->Starts, 2);
    EXPECT_EQ(app.Closes, 2);
}

TEST_F(GameApplication, OutputStartupFailureRollsBackServicesAndAllowsRetry) {
    GameApp app{Config(), Output};
    Output.FailStarts = 1;
    EXPECT_THROW(app.Run(), std::runtime_error);
    EXPECT_EQ(app.Updates.load(), 0);
    EXPECT_EQ(app.Probe->Starts, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
    EXPECT_FALSE(Output.OutputActive);
    EXPECT_EQ(app.GetServices().GetState(), NApplication::EServiceState::STOPPED);
    CloseAfter(app, 3);
    app.Run();
    EXPECT_EQ(app.Probe->Starts, 2);
    EXPECT_EQ(app.Probe->Stops, 2);
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { app.GetServices().Register<int>(); });
}

TEST_F(GameApplication, WorkerCallbackStopClosesAdmissionBeforeOutputAndServicesStop) {
    for (const bool stopInPostUpdate: {false, true}) {
        for (const std::size_t workers: {1U, 2U, 8U}) {
            for (const std::size_t slots: {1U, 2U, 3U}) {
                SCOPED_TRACE(testing::Message()
                             << workers << " workers / " << slots << " slots / post " << stopInPostUpdate);
                Output.Close = false;
                Output.Starts = 0;
                Output.Stops = 0;
                Output.Frames.clear();
                Output.WorldIds.clear();
                Output.Views.clear();
                Output.Selected.clear();
                Output.StopInUpdate = !stopInPostUpdate;
                Output.StopInPostUpdate = stopInPostUpdate;
                GameApp app{Config(workers, slots), Output};
                app.Run();
                EXPECT_TRUE(Output.Close);
                EXPECT_EQ(app.Updates.load(), 1);
                EXPECT_LE(app.Posts.load(), 1);
                EXPECT_EQ(Output.Starts, 1);
                EXPECT_EQ(Output.Stops, 1);
                EXPECT_EQ(app.Probe->Starts, 1);
                EXPECT_EQ(app.Probe->Stops, 1);
                EXPECT_EQ(app.GetFrameDiagnostics().Submitted, app.GetFrameDiagnostics().Recycled);
            }
        }
    }
}

TEST_F(GameApplication, ShutdownRejectsNewJobsAndDrainsAcceptedWorker) {
    GameApp app{Config(1, 3), Output};
    std::binary_semaphore started{0};
    std::binary_semaphore release{0};
    std::atomic<int> completed{0};
    std::optional<NCommon::Job<int>> accepted;
    std::jthread requester;
    std::jthread lateHandoff;
    std::promise<void> handoffFinished;
    std::future<void> handoffResult = handoffFinished.get_future();
    std::atomic<int> mainCommands{0};
    Output.Events = [&] {
        accepted.emplace(app.StartUserJob([&] {
            started.release();
            release.acquire();
            ++completed;
            return 7;
        }));
        started.acquire();
        requester = std::jthread([&] { app.RequestShutdown(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (!app.IsShutdownRequested()) {
            if (std::chrono::steady_clock::now() > deadline) {
                release.release();
                throw std::runtime_error{"shutdown request timeout"};
            }
            std::this_thread::yield();
        }
        EXPECT_FALSE(Output.Close);
        NTest::ExpectError(NCommon::EError::INVALID_STATE,
                           [&] { [[maybe_unused]] NCommon::Job<int> rejected = app.StartUserJob([] { return 9; }); });
        NTest::ExpectError(NCommon::EError::INVALID_STATE,
                           [&] { [[maybe_unused]] NCommon::Job<int> rejected = app.StartUserTask(); });
        app.DispatchMain([&] { ++mainCommands; });
        lateHandoff = std::jthread([&] {
            app.DispatchMain([&] { ++mainCommands; });
            handoffFinished.set_value();
        });
        EXPECT_EQ(handoffResult.wait_for(std::chrono::seconds{1}), std::future_status::ready);
        EXPECT_FALSE(Output.Close);
        release.release();
    };
    app.Run();
    requester.join();
    lateHandoff.join();
    EXPECT_EQ(mainCommands.load(), 0);
    EXPECT_EQ(app.Updates.load(), 0);
    EXPECT_TRUE(Output.Frames.empty());
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(completed.load(), 1);
    ASSERT_TRUE(accepted->IsReady());
    const auto result = accepted->TryTake();
    ASSERT_TRUE(result.has_value());
    if (result->has_value()) {
        EXPECT_EQ(**result, 7);
    } else {
        EXPECT_EQ(result->error().Code, NCommon::EError::CANCELLED);
    }
    EXPECT_EQ(app.Probe->Stops, 1);
    EXPECT_EQ(Output.Stops, 1);
}

TEST_F(GameApplication, StopBetweenCheckpointAndReservationRejectsNewFrame) {
    std::mutex admissionMutex;
    std::atomic_bool stopRequested{false};
    auto factory = std::make_unique<CountingEngineFactory>();
    CountingEngineFactory* observer = factory.get();
    NApplication::NRuntime::FrameLoop loop{Config(1, 1), std::move(factory)};
    loop.SetAdmissionGate(admissionMutex, stopRequested);
    StopAtFrameCheckpoint callbacks{admissionMutex, stopRequested};
    loop.Start();
    EXPECT_FALSE(loop.Step(callbacks));
    EXPECT_EQ(observer->Admissions, 0);
    EXPECT_EQ(callbacks.Updates, 0);
    loop.Stop();
}

TEST_F(GameApplication, StopAfterReservationDiscardsPendingSceneBatch) {
    GameApp app{Config(), Output};
    auto& scenes = app.GetScenes();
    const auto scene = scenes.CreateScene("pending-at-stop");
    app.RequestSceneActivation(scene);
    auto runtime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
            app.GetResources(),
            [](const auto&, const auto&, const auto&, const auto&) {});
    auto* host = runtime.get();
    auto engine =
            NEngine::NRuntime::EngineFactory::Create({.MaxActiveFrames = 1, .WorkerCount = 1}, std::move(runtime));
    engine->Start();
    bool reservedBeforeStop = false;
    const auto frame = host->TryBeginFrame(
            *engine,
            scenes,
            [&](auto& registry) { NApplication::NRuntime::ApplicationAccess::PublishSceneRequests(app, registry); },
            [&](auto& owner) {
                auto reserved = owner.TryBeginFrame();
                if (reserved) {
                    reservedBeforeStop = true;
                    app.RequestShutdown();
                }
                return reserved;
            });
    ASSERT_TRUE(reservedBeforeStop);
    ASSERT_TRUE(frame);
    EXPECT_TRUE(app.IsShutdownRequested());
    EXPECT_FALSE(scenes.GetActiveHandle());
    EXPECT_TRUE(host->AbortFrame(*engine, *frame));
    engine->Stop();
    EXPECT_FALSE(engine->GetLastError());
}

TEST_F(GameApplication, ShutdownInsideRenderDrainsAcceptedFrame) {
    GameApp app{Config(), Output};
    Output.Completed = false;
    int completionQueries = 0;
    Output.OnCompletionQuery = [&] {
        EXPECT_TRUE(Output.OutputActive);
        EXPECT_TRUE(Output.WindowLive);
        EXPECT_EQ(app.Probe->Stops, 0);
        if (++completionQueries == 3) {
            Output.Completed = true;
        }
    };
    Output.OnSubmit = [&] {
        EXPECT_FALSE(Output.Close);
        app.RequestShutdown();
        EXPECT_TRUE(Output.WindowLive);
    };
    app.Run();
    ASSERT_EQ(Output.Frames.size(), 1U);
    EXPECT_EQ(completionQueries, 3);
    EXPECT_EQ(Output.Stops, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
    EXPECT_EQ(app.GetFrameDiagnostics().Submitted, app.GetFrameDiagnostics().Recycled);
}

TEST_F(GameApplication, ShutdownInsideFailingRenderPreservesErrorAndDrains) {
    GameApp app{Config(), Output};
    Output.FailSubmit = true;
    Output.OnSubmit = [&] { app.RequestShutdown(); };
    try {
        app.Run();
        FAIL() << "expected render failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "graph submit failed");
    }
    EXPECT_TRUE(Output.Frames.empty());
    EXPECT_EQ(Output.Stops, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
}

TEST_F(GameApplication, FatalSubmitErrorRefusesRestartAndKeepsOriginalFailure) {
    GameApp app{Config(), Output};
    Output.FailSubmit = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    Output.Events = [&] {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error{"submit failure timeout"};
        }
    };
    try {
        app.Run();
        FAIL() << "expected graph submission failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "graph submit failed");
    }
    const int updates = app.Updates.load();
    const int serviceStarts = app.Probe->Starts;
    const int outputStarts = Output.Starts;
    EXPECT_EQ(Output.Stops, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
    Output.FailSubmit = false;
    try {
        app.Run();
        FAIL() << "fatal presentation restart was accepted";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "graph submit failed");
    }
    EXPECT_EQ(app.Updates.load(), updates);
    EXPECT_EQ(app.Probe->Starts, serviceStarts);
    EXPECT_EQ(Output.Starts, outputStarts);
    EXPECT_EQ(Output.Stops, 1);
}

TEST_F(GameApplication, ServiceStartupFailureClosesOutputAndAllowsRetry) {
    GameApp app{Config(), Output};
    Output.FailServiceStart = true;
    EXPECT_THROW(app.Run(), std::runtime_error);
    EXPECT_EQ(app.Updates.load(), 0);
    EXPECT_EQ(Output.Starts, 0);
    EXPECT_FALSE(Output.OutputActive);
    Output.FailServiceStart = false;
    CloseAfter(app, 3);
    app.Run();
    EXPECT_EQ(app.Probe->Starts, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
}

TEST_F(GameApplication, AlreadyClosedWindowDoesNotAdmitFrames) {
    GameApp app{Config(), Output};
    Output.Close = true;
    app.Run();
    EXPECT_EQ(app.Updates.load(), 0);
    EXPECT_TRUE(Output.Frames.empty());
    EXPECT_EQ(app.Probe->Starts, 1);
    EXPECT_EQ(app.Probe->Stops, 1);
}

TEST_F(GameApplication, ZeroExtentRetainsBoundedFramesAndRecoversWithoutDuplicateUpdate) {
    GameApp app{Config(1, 1), Output};
    Output.Size = {};
    int suspended = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    Output.Events = [&] {
        if (Output.Suspended) {
            EXPECT_LE(app.Updates.load(), 1);
            EXPECT_TRUE(Output.Frames.empty());
            if (++suspended == 8) {
                Output.Size = {160, 120};
            }
        }
        if (Output.Frames.size() >= 3) {
            app.RequestShutdown();
        }
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error{"suspended game timeout"};
        }
    };
    app.Run();
    EXPECT_EQ(suspended, 8);
    EXPECT_EQ(Output.Frames.front().ApplicationFrameIndex, 0U);
    EXPECT_EQ(app.GetFrameDiagnostics().Submitted, app.GetFrameDiagnostics().Recycled);
}

TEST_F(GameApplication, InvalidModeAndFrameBoundFailBeforeCreatingOutput) {
    auto config = Config();
    config.Game->RenderingMode = static_cast<NApplication::ERenderingMode>(99);
    NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { GameApp app{config, Output}; });
    config = Config();
    config.MaxActiveFrames = 0;
    NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { GameApp app{config, Output}; });
    EXPECT_EQ(Output.Created, 0);
    EXPECT_EQ(Output.WindowDestroyed, 0);
}

TEST_F(GameApplication, UnavailableOutputRollsBackWindowAndDoesNotPublishCallbacks) {
    NApplication::NRuntime::SetGameOutputFactoryForTests(
            [](NWindow::Window&,
               const NGraphics::PresentationConfig&) -> std::unique_ptr<NApplication::NRuntime::IGameOutput> {
                GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "unavailable test backend");
            });
    NTest::ExpectError(NCommon::EError::UNSUPPORTED, [&] { GameApp app{Config(), Output}; });
    EXPECT_EQ(Output.WindowDestroyed, 1);
    EXPECT_EQ(Output.Created, 0);
}

TEST_F(GameApplication, DisabledModeRetainsLegacyCpuPath) {
    auto config = Config();
    config.Presentation.reset();
    config.Game->RenderingMode = NApplication::ERenderingMode::DISABLED;
    class Legacy final: public NApplication::Application {
    public:
        using Application::Application;
        int Updates = 0;

    private:
        void OnUpdate() override {
            ++Updates;
            RequestShutdown();
        }
    } app{config};
    app.Run();
    EXPECT_EQ(app.Updates, 1);
    EXPECT_EQ(Output.Created, 0);
}

} // namespace

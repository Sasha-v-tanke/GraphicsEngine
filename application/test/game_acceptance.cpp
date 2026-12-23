#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

// Keep this boundary because the repository formatter otherwise merges GoogleTest into project headers.
#include "../../samples/sample_9_first_3d_game/consumer/temporary_assets.h"
#include "../../samples/sample_9_first_3d_game/startup_assets.h"

#include <application/application.h>
#include <application/runtime/game_output.h>
#include <application/service_manager.h>
#include <graphics/backend/completion_access.h>
#include <renderer/render_components.h>
#include <resources/mesh_data.h>
#include <resources/resource_manager.h>
#include <window/engine/engine.h>
#include <window/engine/factory.h>

namespace {

struct Harness {
    std::thread::id Owner = std::this_thread::get_id();
    std::function<void()> Events;
    std::vector<float> Cameras;
    std::vector<std::uint64_t> Worlds;
    std::uint64_t Submissions = 0;
    bool Closed = false;
    bool OutputStopped = false;
};

thread_local Harness* g_harness = nullptr;

class Window final: public NWindow::NEngine::IWindowEngine {
public:
    void AttachEventSink(NWindow::NEngine::IWindowEventSink&) override {
    }
    void SetTitle(std::string_view) override {
    }
    void SetSize(NWindow::WindowSize) override {
    }
    [[nodiscard]] NWindow::WindowSize GetSize() const override {
        return {160, 120};
    }
    [[nodiscard]] NWindow::WindowSize GetFramebufferSize() const override {
        return {160, 120};
    }
    [[nodiscard]] bool ShouldClose() const override {
        return g_harness->Closed;
    }
    void RequestClose() override {
        g_harness->Closed = true;
    }
    [[nodiscard]] bool ResetCloseRequest() override {
        g_harness->Closed = false;
        return true;
    }
    void ProcessEvents() override {
        if (g_harness->Events) {
            g_harness->Events();
        }
    }
};

class Output final: public NApplication::NRuntime::IGameOutput {
public:
    void Start() override {
        g_harness->OutputStopped = false;
    }
    void SetPresentationSize(int, int) override {
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld&,
                                                  const NRenderer::RenderPlan&) override {
        throw std::runtime_error{"view selection was omitted"};
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan,
                                                  const NRenderer::ViewSelection& view) override {
        EXPECT_EQ(std::this_thread::get_id(), g_harness->Owner);
        EXPECT_EQ(world.GetFrame(), plan.GetFrame());
        EXPECT_EQ(world.GetFrame(), view.GetFrame());
        if (!view.GetCamera()) {
            throw std::runtime_error{"each submission requires exactly one camera"};
        }
        g_harness->Cameras.push_back(view.GetCamera()->WorldTransform.Translation.X);
        g_harness->Worlds.push_back(world.GetDelta().WorldId);
        return {.Status = NGraphics::EFrameSubmissionStatus::PRESENTED,
                .Completion = NGraphics::CompletionSet{
                        NGraphics::NBackend::CompletionAccess::Make(1, ++g_harness->Submissions)}};
    }
    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(const NGraphics::CompletionSet&) const override {
        return NGraphics::ECompletionStatus::SUCCEEDED;
    }
    [[nodiscard]] NGraphics::ESubmissionDrainStatus DrainSubmissions(const NGraphics::CompletionSet&) override {
        return NGraphics::ESubmissionDrainStatus::UNCONFIRMED;
    }
    void Stop() noexcept override {
        g_harness->OutputStopped = true;
    }
};

std::unique_ptr<NWindow::NEngine::IWindowEngine> MakeWindow(const NWindow::WindowConfig&) {
    return std::make_unique<Window>();
}

std::unique_ptr<NApplication::NRuntime::IGameOutput> MakeOutput(NWindow::Window&,
                                                                const NGraphics::PresentationConfig&) {
    return std::make_unique<Output>();
}

class HarnessScope final {
public:
    explicit HarnessScope(Harness& harness) {
        g_harness = &harness;
        NWindow::NEngine::SetWindowEngineFactoryForTests(&MakeWindow);
        NApplication::NRuntime::SetGameOutputFactoryForTests(&MakeOutput);
    }

    ~HarnessScope() {
        NApplication::NRuntime::SetGameOutputFactoryForTests(nullptr);
        NWindow::NEngine::SetWindowEngineFactoryForTests(nullptr);
        g_harness = nullptr;
    }
};

struct Session {
    int Starts = 0;
    int Stops = 0;

    void Start(const NApplication::ServiceContext&) {
        ++Starts;
    }
    void Stop() {
        EXPECT_TRUE(g_harness->OutputStopped);
        ++Stops;
    }
};

class App final: public NApplication::Application {
public:
    App(std::size_t workers, std::size_t frames)
        : Application({.Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
                       .MaxActiveFrames = frames,
                       .WorkerCount = workers,
                       .Game = NApplication::GameConfig{}})
        , SessionRef(GetServices().Register<Session>())
        , View(GetMainWindowView()) {
        SharedMesh = GetResources().Request<NResources::MeshData>({"mesh", "acceptance/shared"});
        GetResources().PublishReady(GetResources().BeginLoading(SharedMesh), std::make_shared<NResources::MeshData>());
        First = CreateScene("first", 1.0F);
        Second = CreateScene("second", 2.0F);
        GetScenes().Activate(First.Handle);
        BindCamera(View, First.Handle, First.Camera);
        Resources = &GetResources();
    }

    struct SceneData {
        NScene::SceneHandle Handle;
        std::shared_ptr<NScene::Scene> Source;
        NEcs::EntityReference Camera;
        NEcs::EntityReference Model;
    };

    Session& SessionRef;
    NApplication::ViewHandle View;
    SceneData First;
    SceneData Second;
    NResources::ResourceManager* Resources = nullptr;
    NResources::ResourceHandle<NResources::MeshData> SharedMesh;
    int Updates = 0;
    int Posts = 0;

private:
    SceneData CreateScene(const char* name, float x) {
        SceneData result;
        result.Handle = GetScenes().CreateScene(name);
        result.Source = GetScenes().Acquire(result.Handle);
        result.Camera = result.Source->CreateEntity("camera")
                                .AddComponent<NRenderer::TransformComponent>(
                                        NRenderer::TransformComponent{.Value = {.Translation = {x, 0.0F, 4.0F}}})
                                .AddComponent<NRenderer::CameraComponent>()
                                .GetReference();
        result.Model = result.Source->CreateEntity("model")
                               .AddComponent<NRenderer::TransformComponent>()
                               .AddComponent<NRenderer::RenderableComponent>(
                                       NRenderer::RenderableComponent{.Mesh = SharedMesh, .Material = {}})
                               .GetReference();
        return result;
    }

    void OnUpdate() override {
        EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
        EXPECT_EQ(Resources, &GetResources());
        EXPECT_EQ(&SessionRef, &GetServices().Get<Session>());
        ++Updates;
    }

    void OnPostUpdate() override {
        EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
        EXPECT_EQ(Posts + 1, Updates);
        ++Posts;
        SceneData& scene = Posts <= 3 ? First : Second;
        scene.Source->GetWorld().GetComponent<NRenderer::TransformComponent>(scene.Model.Identity).Value.Translation.Y =
                static_cast<float>(Posts);
        if (Posts == 3) {
            RequestSceneActivation(Second.Handle);
            RequestCameraBinding(View, Second.Handle, Second.Camera);
            RequestSceneUnload(First.Handle);
        }
        // Stop at a completed user callback pair, not during the next admitted update.
        if (Posts == 10) {
            RequestShutdown();
        }
    }
};

TEST(GameAcceptance, ManualSceneSwitchAndCameraSelectionAcrossWorkerFrameMatrix) {
    for (const std::size_t workers: {1U, 2U, 8U}) {
        for (const std::size_t frames: {1U, 2U, 3U}) {
            SCOPED_TRACE(testing::Message() << workers << " workers / " << frames << " frames");
            Harness harness;
            HarnessScope scope{harness};
            App app{workers, frames};
            const NApplication::ServiceManager* services = &app.GetServices();
            const NResources::ResourceManager* resources = &app.GetResources();
            const std::uint64_t firstWorld = app.First.Camera.WorldId;
            const std::uint64_t secondWorld = app.Second.Camera.WorldId;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            harness.Events = [&] {
                if (std::chrono::steady_clock::now() > deadline) {
                    throw std::runtime_error{"game acceptance matrix timed out"};
                }
            };
            app.Run();
            EXPECT_EQ(services, &app.GetServices());
            EXPECT_EQ(resources, &app.GetResources());
            EXPECT_EQ(app.SessionRef.Starts, 1);
            EXPECT_EQ(app.SessionRef.Stops, 1);
            EXPECT_TRUE(harness.OutputStopped);
            EXPECT_EQ(app.Updates, app.Posts);
            EXPECT_EQ(app.Posts, 10);
            EXPECT_FALSE(app.GetScenes().IsRegistered(app.First.Handle));
            EXPECT_TRUE(app.GetScenes().IsRegistered(app.Second.Handle));
            EXPECT_TRUE(app.GetResources().TryAcquire(app.SharedMesh));
            EXPECT_EQ(app.Second.Source->GetWorld()
                              .GetComponent<NRenderer::RenderableComponent>(app.Second.Model.Identity)
                              .Mesh,
                      app.SharedMesh);
            ASSERT_GE(harness.Worlds.size(), 6U);
            ASSERT_EQ(harness.Cameras.size(), harness.Worlds.size());
            EXPECT_EQ(harness.Worlds.front(), firstWorld);
            EXPECT_EQ(harness.Worlds.back(), secondWorld);
            EXPECT_FLOAT_EQ(harness.Cameras.front(), 1.0F);
            EXPECT_FLOAT_EQ(harness.Cameras.back(), 2.0F);
            EXPECT_EQ(app.GetFrameDiagnostics().Submitted, app.GetFrameDiagnostics().Completed);
            EXPECT_EQ(app.GetFrameDiagnostics().Completed, app.GetFrameDiagnostics().Recycled);
        }
    }
}

void CheckMissingAssetBeforeRun(const char* validFile) {
    NFirst3DGame::TemporaryAssets assets;
    std::filesystem::copy_file(std::filesystem::path{GRAPHICS_ENGINE_FIRST_3D_GAME_ASSETS} / validFile,
                               assets.GetPath() / validFile);
    Harness harness;
    HarnessScope scope{harness};
    {
        NApplication::Application app{{.Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
                                       .MaxActiveFrames = 1,
                                       .WorkerCount = 2,
                                       .Game = NApplication::GameConfig{}}};
        Session& session = app.GetServices().Register<Session>();
        try {
            (void)NFirst3DGame::LoadRequiredAssets(app.GetResources(), assets.GetPath());
            FAIL() << "missing required asset accepted";
        } catch (const std::runtime_error& error) {
            EXPECT_STREQ(error.what(), "Mesh or image failed to load; check the assets directory");
        }
        EXPECT_FALSE(app.GetScenes().GetActiveHandle().has_value());
        EXPECT_EQ(session.Starts, 0);
        EXPECT_EQ(session.Stops, 0);
        EXPECT_EQ(app.GetFrameDiagnostics().Submitted, 0U);
        EXPECT_EQ(app.GetFrameDiagnostics().Completed, 0U);
        EXPECT_EQ(app.GetFrameDiagnostics().Recycled, 0U);
    }
    EXPECT_EQ(harness.Submissions, 0U);
    EXPECT_TRUE(harness.Worlds.empty());
}

TEST(GameAcceptance, MissingObjRejectsRequiredAssetsBeforeRun) {
    CheckMissingAssetBeforeRun("checker.png");
}

TEST(GameAcceptance, MissingPngRejectsRequiredAssetsBeforeRun) {
    CheckMissingAssetBeforeRun("cube.obj");
}

} // namespace

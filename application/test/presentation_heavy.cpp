#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <glfw.h>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <application/application.h>
#include <application/runtime/frame_loop.h>
#include <graphics/graphics.h>
#include <graphics/vulkan/test/presentation/wsi_result_override.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>
#include <renderer/render_components.h>
#include <window/engine/GLFW/window_engine.h>
#include <window/internal/window_engine_access.h>
#include <window/window.h>
#include <window/window_runtime.h>

namespace {
NApplication::ApplicationConfig Config(std::size_t count, std::atomic<int>& validationErrors) {
    NWindow::WindowConfig window{NWindow::EWindowType::GLFW};
    window.Title = "First GPU Frame integration";
    window.Size = {.Width = 160, .Height = 120};
    return {
            .Window = window,
            .MaxActiveFrames = count,
            .WorkerCount = 2,
            .Presentation =
                    NGraphics::PresentationConfig{
                            .RequireValidation = true,
                            .ValidationErrorHandler =
                                    [&validationErrors](std::string_view message) {
                                        ++validationErrors;
                                        std::cerr << message << '\n';
                                    },
                    },
    };
}

class ClearApplication final: public NApplication::Application {
public:
    ClearApplication(std::size_t count, std::atomic<int>& validationErrors)
        : Application(Config(count, validationErrors)) {
    }

private:
    void OnUpdate() override {
        const auto stats = GetFrameDiagnostics();
        if (!m_resized && stats.Submitted >= 5) {
            RunOnMainThread([this] { GetWindow().SetSize({.Width = 240, .Height = 180}); });
            m_resized = true;
        }
        if (stats.Submitted >= 24) {
            RequestShutdown();
        }
        if (std::chrono::steady_clock::now() - m_started > std::chrono::seconds{15}) {
            throw std::runtime_error{"First GPU Frame integration timed out"};
        }
    }
    bool m_resized = false;
    std::chrono::steady_clock::time_point m_started = std::chrono::steady_clock::now();
};

bool UnsupportedEnvironment(const NCommon::Exception& error) {
    const auto& message = error.GetMessage();
    return message.find("VK_ERROR_INCOMPATIBLE_DRIVER") != std::string::npos ||
           message.find("Failed to initialize GLFW") != std::string::npos ||
           message.find("Failed to create GLFW window") != std::string::npos ||
           message.find("Failed to get GLFW Vulkan instance extensions") != std::string::npos ||
           message.find("validation layer") != std::string::npos ||
           message.find("No suitable Vulkan physical device") != std::string::npos;
}

void RunClearApplication(std::size_t count) {
    std::atomic<int> validationErrors{0};
    // Only initialization unavailability may skip. Runtime/validation failures always fail.
    std::unique_ptr<ClearApplication> application;
    try {
        application = std::make_unique<ClearApplication>(count, validationErrors);
    } catch (const NCommon::Exception& error) {
        if (UnsupportedEnvironment(error) && validationErrors == 0) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
    application->Run();
    const auto diagnostics = application->GetFrameDiagnostics();
    EXPECT_GE(diagnostics.Submitted, 24);
    EXPECT_EQ(diagnostics.Submitted, diagnostics.Completed);
    EXPECT_EQ(diagnostics.Completed, diagnostics.Recycled);
    application.reset();
    EXPECT_EQ(validationErrors.load(), 0);
}

TEST(ApplicationPresentation, SingleFrameRingResizeAndShutdown) {
    RunClearApplication(1);
}
TEST(ApplicationPresentation, MultipleFrameRingResizeAndShutdown) {
    RunClearApplication(3);
}
} // namespace

namespace {
class LifecycleCallbacks final: public NApplication::NRuntime::IFrameLoopCallbacks {
public:
    void OnUpdate() override {
        ++Updates;
    }
    void OnPostUpdate() override {
        ++Draws;
    }
    std::atomic<std::uint64_t> Updates = 0;
    std::atomic<std::uint64_t> Draws{0};
};

void RunPresentationLifecycle(std::size_t count) {
    std::atomic<int> validationErrors{0};
    const auto config = Config(count, validationErrors);
    std::unique_ptr<NWindow::WindowRuntime> windowRuntime;
    std::unique_ptr<NWindow::Window> window;
    std::unique_ptr<NGraphics::Graphics> graphics;
    try {
        windowRuntime = std::make_unique<NWindow::WindowRuntime>();
        window = std::make_unique<NWindow::Window>(config.Window);
        auto presentation = *config.Presentation;
        presentation.MaxActiveFrames = count;
        graphics = NGraphics::CreatePresentationGraphics(*window, presentation);
    } catch (const NCommon::Exception& error) {
        if (UnsupportedEnvironment(error) && validationErrors == 0) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
    {
        // Exercise the same Engine/checkpoint/presentation pump as Application, controlling only platform intake.
        NApplication::NRuntime::FrameLoop loop{config, std::move(graphics)};
        const NVulkan::NTest::SwapchainResultOverride results;
        LifecycleCallbacks callbacks;
        auto& native =
                dynamic_cast<NWindow::NEngine::NGlfw::IGlfwWindowEngine&>(NWindow::NInternal::GetWindowEngine(*window))
                        .GetGlfwWindow();
        auto step = [&](bool suspended) {
            window->ProcessEvents();
            const auto size = suspended ? NWindow::WindowSize{} : window->GetFramebufferSize();
            loop.PumpPresentation(size.Width, size.Height);
            loop.Step(callbacks);
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        };
        auto advance = [&](std::uint64_t target) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
            while (loop.GetDiagnostics().Submitted < target && std::chrono::steady_clock::now() < deadline) {
                step(false);
            }
            return loop.GetDiagnostics().Submitted == target;
        };
        loop.Start();
        ASSERT_TRUE(advance(5));
        for (int cycle = 0; cycle < 2; ++cycle) {
            const auto submitted = loop.GetDiagnostics().Submitted;
            glfwIconifyWindow(&native);
            // Some WSI implementations retain a nonzero framebuffer when iconified. Supply zero extent explicitly.
            for (int index = 0; index < 100; ++index) {
                step(true);
            }
            const auto updates = callbacks.Updates.load();
            const auto draws = callbacks.Draws.load();
            for (int index = 0; index < 20; ++index) {
                step(true);
            }
            EXPECT_EQ(loop.GetDiagnostics().Submitted, submitted);
            EXPECT_EQ(callbacks.Updates, updates);
            EXPECT_EQ(callbacks.Draws, draws);
            glfwRestoreWindow(&native);
            window->SetSize({.Width = 200 + cycle * 16, .Height = 160 + cycle * 16});
            ASSERT_TRUE(advance(submitted + 4));
        }
        // Inject statuses at the Vulkan dispatch boundary; successful acquire/present still reach the real driver.
        for (const auto status: {VK_NOT_READY, VK_ERROR_OUT_OF_DATE_KHR, VK_SUBOPTIMAL_KHR}) {
            const auto submitted = loop.GetDiagnostics().Submitted;
            NVulkan::NTest::SwapchainResultOverride::NextAcquire = status;
            ASSERT_TRUE(advance(submitted + 2));
            EXPECT_FALSE(NVulkan::NTest::SwapchainResultOverride::NextAcquire.has_value());
        }
        for (const auto status: {VK_ERROR_OUT_OF_DATE_KHR, VK_SUBOPTIMAL_KHR}) {
            const auto submitted = loop.GetDiagnostics().Submitted;
            NVulkan::NTest::SwapchainResultOverride::NextPresent = status;
            ASSERT_TRUE(advance(submitted + 2));
            EXPECT_FALSE(NVulkan::NTest::SwapchainResultOverride::NextPresent.has_value());
        }
        loop.Stop();
        loop.CheckError();
        const auto diagnostics = loop.GetDiagnostics();
        EXPECT_EQ(diagnostics.Submitted, diagnostics.Completed);
        EXPECT_EQ(diagnostics.Completed, diagnostics.Recycled);
        loop.Start();
        ASSERT_TRUE(advance(5));
        loop.Stop();
        loop.CheckError();
        EXPECT_EQ(loop.GetDiagnostics().Submitted, loop.GetDiagnostics().Recycled);
    }
    window.reset();
    windowRuntime.reset();
    EXPECT_EQ(validationErrors.load(), 0);
}

TEST(ApplicationPresentation, SingleFrameRingZeroExtentRestoreAndControlledWsiStatuses) {
    RunPresentationLifecycle(1);
}
TEST(ApplicationPresentation, MultipleFrameRingZeroExtentRestoreAndControlledWsiStatuses) {
    RunPresentationLifecycle(3);
}
TEST(ApplicationPresentation, MainCommandWakesNativeWindowEventWait) {
    NWindow::WindowRuntime runtime;
    NWindow::WindowConfig config{NWindow::EWindowType::GLFW};
    config.Size = {.Width = 160, .Height = 120};
    NWindow::Window window{config};
    auto& native = NWindow::NInternal::GetWindowEngine(window);
    NApplication::NRuntime::MainExecutor executor;
    const auto generation = executor.Start({&native, [](void* engine) noexcept {
                                                static_cast<NWindow::NEngine::IWindowEngine*>(engine)->WakeEventLoop();
                                            }});
    window.ProcessEvents();
    const std::thread::id owner = std::this_thread::get_id();
    bool ran = false;
    auto producer = std::async(std::launch::async, [&] {
        auto completion = executor.Post(generation, [&] {
            EXPECT_EQ(std::this_thread::get_id(), owner);
            ran = true;
        });
        return completion.Wait();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (executor.GetPendingCount() == 0 && std::chrono::steady_clock::now() < deadline) {
        native.WaitEvents(std::chrono::milliseconds{100});
    }
    EXPECT_EQ(executor.Drain(), 1);
    executor.Stop();
    EXPECT_EQ(producer.get(), NApplication::NRuntime::EMainCommandState::COMPLETED);
    EXPECT_TRUE(ran);
}

} // namespace

namespace {
class StandardGameApplication final: public NApplication::Application {
public:
    StandardGameApplication(std::size_t slots, std::atomic<int>& errors, bool camera)
        : Application(GameConfig(slots, errors)) {
        EXPECT_FALSE(GetScenes().GetActiveHandle());
        const auto scene = GetScenes().CreateScene("manual-game-smoke");
        if (camera) {
            auto& world = GetScenes().Acquire(scene)->GetWorld();
            const auto entity = world.CreateEntity();
            world.AddComponent<NRenderer::TransformComponent>(entity);
            world.AddComponent<NRenderer::CameraComponent>(entity);
            BindCamera(GetMainWindowView(), scene, world.GetEntityReference(entity));
        }
        GetScenes().Activate(scene);
    }
    int Closes = 0;

private:
    void OnClose() override {
        ++Closes;
    }
    static NApplication::ApplicationConfig GameConfig(std::size_t slots, std::atomic<int>& errors) {
        auto config = Config(slots, errors);
        config.Game = NApplication::GameConfig{};
        config.Presentation->MaxActiveFrames = 99;
        return config;
    }
    void OnUpdate() override {
        const auto stats = GetFrameDiagnostics();
        if (!m_resized && stats.Submitted >= 4) {
            RunOnMainThread([this] { GetWindow().SetSize({240, 180}); });
            m_resized = true;
        }
        if (stats.Submitted >= 12) {
            RequestShutdown();
        }
        if (std::chrono::steady_clock::now() - m_started > std::chrono::seconds{15}) {
            throw std::runtime_error{"Standard Game presentation timed out"};
        }
    }
    bool m_resized = false;
    std::chrono::steady_clock::time_point m_started = std::chrono::steady_clock::now();
};

void RunGameApplication(std::size_t slots, bool camera) {
    std::atomic<int> errors{0};
    std::unique_ptr<StandardGameApplication> app;
    try {
        app = std::make_unique<StandardGameApplication>(slots, errors, camera);
    } catch (const NCommon::Exception& error) {
        if (UnsupportedEnvironment(error)) {
            GTEST_SKIP() << error.what();
        }
        throw;
    }
    for (int run = 0; run < 2; ++run) {
        app->Run();
        const auto stats = app->GetFrameDiagnostics();
        EXPECT_GE(stats.Submitted, 12U);
        EXPECT_EQ(stats.Submitted, stats.Completed);
        EXPECT_EQ(stats.Completed, stats.Recycled);
        EXPECT_EQ(app->Closes, run + 1);
    }
    app.reset();
    EXPECT_EQ(errors.load(), 0);
}

TEST(ApplicationPresentation, StandardGameEmptyScene) {
    RunGameApplication(1, false);
}
TEST(ApplicationPresentation, StandardGameExplicitCamera) {
    RunGameApplication(3, true);
}
} // namespace

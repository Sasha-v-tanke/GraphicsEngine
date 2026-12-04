#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <application/application.h>
#include <application/application_config.h>
#include <application/runtime/application_access.h>
#include <application/runtime/frame_loop.h>
#include <engine/runtime/frame_runtime.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>
#include <lib/logging/sinks.h>
#include <tests/common/test_error.h>
#include <window/engine/engine.h>
#include <window/engine/event_sink.h>
#include <window/engine/factory.h>
#include <window/window_config.h>

namespace {

using namespace std::chrono_literals;

struct FakeWindowState {
    NWindow::NEngine::IWindowEventSink* Sink = nullptr;
    void (*OnProcessEvents)(FakeWindowState& state) = nullptr;
    std::function<void()> EventAction;
    bool ShouldClose = false;
    bool EmitCloseOnNextProcessEvents = false;
    int ProcessEventsCount = 0;
    int RequestCloseCount = 0;
    int DestroyedCount = 0;
    std::vector<std::string> Events;
};

thread_local FakeWindowState* g_fakeState = nullptr;

class FakeWindowEngine final: public NWindow::NEngine::IWindowEngine {
public:
    explicit FakeWindowEngine(FakeWindowState& state)
        : m_state(state) {
    }

    ~FakeWindowEngine() override {
        m_state.Events.emplace_back("window.destroy");
        ++m_state.DestroyedCount;
    }

    void AttachEventSink(NWindow::NEngine::IWindowEventSink& eventSink) override {
        m_state.Sink = &eventSink;
    }

    void SetTitle(std::string_view) override {
    }

    void SetSize(NWindow::WindowSize size) override {
        m_size = size;
    }

    [[nodiscard]] NWindow::WindowSize GetSize() const override {
        return m_size;
    }

    [[nodiscard]] NWindow::WindowSize GetFramebufferSize() const override {
        return m_size;
    }

    [[nodiscard]] bool ShouldClose() const override {
        return m_state.ShouldClose;
    }

    void RequestClose() override {
        m_state.Events.emplace_back("window.request-close");
        ++m_state.RequestCloseCount;
        m_state.ShouldClose = true;
    }

    void ProcessEvents() override {
        m_state.Events.emplace_back("window.events");
        ++m_state.ProcessEventsCount;

        if (m_state.EventAction) {
            m_state.EventAction();
        }
        if (m_state.OnProcessEvents != nullptr) {
            m_state.OnProcessEvents(m_state);
        }

        if (m_state.EmitCloseOnNextProcessEvents) {
            m_state.EmitCloseOnNextProcessEvents = false;
            m_state.ShouldClose = true;
            m_state.Sink->HandleClose();
        }
    }

private:
    FakeWindowState& m_state;
    NWindow::WindowSize m_size{};
};

std::unique_ptr<NWindow::NEngine::IWindowEngine> CreateFakeWindowEngine(const NWindow::WindowConfig&) {
    return std::make_unique<FakeWindowEngine>(*g_fakeState);
}

class BlockingFirstDrawRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    void Update(const NEngine::NRuntime::FrameContext&) override {
    }

    void Draw(const NEngine::NRuntime::FrameContext& frame) override {
        {
            std::lock_guard lock{m_mutex};
            ++m_drawCount;
        }

        m_condition.notify_all();

        if (frame.GetFrame().GetFrameIndex() == 0) {
            std::unique_lock lock{m_mutex};
            m_condition.wait(lock, [this] { return m_finishFirstDraw; });
        }

        if (frame.GetFrame().GetFrameIndex() == 0) {
            {
                std::lock_guard lock{m_mutex};
                m_firstDrawFinished = true;
            }

            m_condition.notify_all();
        }
    }

    [[nodiscard]] bool WaitFirstDrawFinished(std::chrono::milliseconds timeout) {
        std::unique_lock lock{m_mutex};
        return m_condition.wait_for(lock, timeout, [this] { return m_firstDrawFinished; });
    }

    [[nodiscard]] bool WaitDrawCountAtLeast(int drawCount, std::chrono::milliseconds timeout) {
        std::unique_lock lock{m_mutex};
        return m_condition.wait_for(lock, timeout, [this, drawCount] { return m_drawCount >= drawCount; });
    }

    void FinishFirstDraw() {
        {
            std::lock_guard lock{m_mutex};
            m_finishFirstDraw = true;
        }

        m_condition.notify_all();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_condition;
    int m_drawCount = 0;
    bool m_finishFirstDraw = false;
    bool m_firstDrawFinished = false;
};

class FinishFirstDrawGuard final {
public:
    explicit FinishFirstDrawGuard(BlockingFirstDrawRuntime& runtime) noexcept
        : m_runtime(&runtime) {
    }

    ~FinishFirstDrawGuard() {
        if (m_runtime != nullptr) {
            m_runtime->FinishFirstDraw();
        }
    }

    void Release() noexcept {
        m_runtime = nullptr;
    }

private:
    BlockingFirstDrawRuntime* m_runtime = nullptr;
};

class BlockingEngineFactory final: public NApplication::NRuntime::IEngineFactory {
public:
    [[nodiscard]] std::unique_ptr<NEngine::Engine> Create(NEngine::EngineConfig config) override {
        auto runtime = std::make_unique<BlockingFirstDrawRuntime>();
        Runtime = runtime.get();

        return NEngine::NRuntime::EngineFactory::Create(config, std::move(runtime));
    }

    BlockingFirstDrawRuntime* Runtime = nullptr;
};

class RecordingFrameLoopCallbacks final: public NApplication::NRuntime::IFrameLoopCallbacks {
public:
    explicit RecordingFrameLoopCallbacks(std::vector<std::string>& events)
        : m_events(events) {
    }

    void OnUpdate() override {
        ++Updates;
    }

    void OnPostUpdate() override {
        const int count = Updates.load();
        EXPECT_EQ(Draws.load() + 1, count);
        m_events.emplace_back("user.update");
        m_events.emplace_back("user.post-update");
        Draws.store(count);
    }

public:
    std::atomic<int> Updates{0};
    std::atomic<int> Draws{0};

private:
    std::vector<std::string>& m_events;
};

class FailingAsyncExtractionRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    void Update(const NEngine::NRuntime::FrameContext&) override {
        ++Updates;
    }

    NCommon::TaskHandle ScheduleExtract(const NEngine::NRuntime::FrameContext&, NCommon::TaskContext& task) override {
        const NCommon::TaskHandle dependencies[] = {task.GetTask()};
        return task.Spawn([](NCommon::TaskContext&) { throw std::runtime_error{"Async extraction failed"}; },
                          dependencies);
    }

    void Draw(const NEngine::NRuntime::FrameContext&) override {
        ++Draws;
    }

    std::atomic<int> Updates{0};
    std::atomic<int> Draws{0};
};

class FailingAsyncExtractionFactory final: public NApplication::NRuntime::IEngineFactory {
public:
    std::unique_ptr<NEngine::Engine> Create(NEngine::EngineConfig config) override {
        auto runtime = std::make_unique<FailingAsyncExtractionRuntime>();
        Runtime = runtime.get();
        auto engine = NEngine::NRuntime::EngineFactory::Create(config, std::move(runtime));
        Engine = engine.get();
        return engine;
    }

    NEngine::Engine* Engine = nullptr;
    FailingAsyncExtractionRuntime* Runtime = nullptr;
};

NApplication::ApplicationConfig MakeConfig() {
    return {
            .Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
            .MaxActiveFrames = 2,
            .WorkerCount = 1,
    };
}

class ApplicationTest: public testing::Test {
protected:
    void SetUp() override {
        g_fakeState = &m_state;
        NWindow::NEngine::SetWindowEngineFactoryForTests(&CreateFakeWindowEngine);
    }

    void TearDown() override {
        NWindow::NEngine::SetWindowEngineFactoryForTests(nullptr);
        g_fakeState = nullptr;
    }

    FakeWindowState m_state;
};

class RecordingApplication: public NApplication::Application {
public:
    explicit RecordingApplication(const NApplication::ApplicationConfig& config, FakeWindowState& state)
        : Application(config)
        , m_state(state) {
    }

protected:
    void OnUpdate() override {
        RunOnMainThread([this] { m_state.Events.emplace_back("user.update"); });

        if (ThrowFromUpdate) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Injected update failure");
        }

        if (CloseFromUpdate) {
            RequestShutdown();
        }
    }

    void OnPostUpdate() override {
        RunOnMainThread([this] { m_state.Events.emplace_back("user.post-update"); });

        if (ThrowFromPostUpdate) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Injected post-update failure");
        }

        if (CloseFromPostUpdate) {
            RequestShutdown();
        }
    }

    void OnClose() override {
        m_state.Events.emplace_back("user.close");

        if (CloseFromCallback) {
            RequestShutdown();
        }
    }

private:
    FakeWindowState& m_state;

public:
    bool CloseFromUpdate = false;
    bool CloseFromPostUpdate = false;
    bool CloseFromCallback = false;
    bool ThrowFromUpdate = false;
    bool ThrowFromPostUpdate = false;
};

std::vector<std::string> CallbackEvents(const std::vector<std::string>& events) {
    std::vector<std::string> result;
    for (const auto& event: events) {
        if (event != "window.events") {
            result.push_back(event);
        }
    }
    return result;
}

template<typename Predicate>
bool PumpUntil(NApplication::NRuntime::FrameLoop& loop,
               NApplication::NRuntime::IFrameLoopCallbacks& callbacks,
               Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
        if (!loop.Step(callbacks)) {
            loop.WaitForProgress();
        }
    }
    return ready();
}

TEST_F(ApplicationTest, RunProcessesFramesUntilClose) {
    RecordingApplication application{MakeConfig(), m_state};
    application.CloseFromUpdate = true;

    application.Run();

    EXPECT_EQ(m_state.RequestCloseCount, 1);
    EXPECT_GE(m_state.ProcessEventsCount, 1);
    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.update",
                      "window.request-close",
                      "user.close",
              }));
}

TEST_F(ApplicationTest, RunsUpdateAndPostUpdateOnWorkers) {
    const std::thread::id applicationThread = std::this_thread::get_id();

    class ThreadCheckingApplication final: public RecordingApplication {
    public:
        ThreadCheckingApplication(const NApplication::ApplicationConfig& config,
                                  FakeWindowState& state,
                                  std::thread::id expectedThread)
            : RecordingApplication(config, state)
            , m_expectedThread(expectedThread) {
        }

    protected:
        void OnUpdate() override {
            EXPECT_NE(std::this_thread::get_id(), m_expectedThread);
            EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
            RecordingApplication::OnUpdate();
        }

        void OnPostUpdate() override {
            EXPECT_NE(std::this_thread::get_id(), m_expectedThread);
            EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
            RecordingApplication::OnPostUpdate();
        }

    private:
        std::thread::id m_expectedThread;
    };

    ThreadCheckingApplication application{MakeConfig(), m_state, applicationThread};
    application.CloseFromPostUpdate = true;

    application.Run();

    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.update",
                      "user.post-update",
                      "window.request-close",
                      "user.close",
              }));
}

TEST_F(ApplicationTest, RejectsInvalidCheckpointOrder) {
    NApplication::NRuntime::FrameLoop frameLoop{MakeConfig()};

    frameLoop.Start();
    EXPECT_THROW(frameLoop.EngineDrawCheckpoint(), NCommon::Exception);
    EXPECT_THROW(frameLoop.EngineUpdateCheckpoint(), NCommon::Exception);
}

TEST_F(ApplicationTest, AllowsShutdownRequestFromWindowCallback) {
    RecordingApplication application{MakeConfig(), m_state};
    application.CloseFromCallback = true;

    m_state.EmitCloseOnNextProcessEvents = true;

    application.Run();

    EXPECT_EQ(m_state.RequestCloseCount, 0);
    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.close",
              }));
}

TEST_F(ApplicationTest, DoesNotRepeatUserCallbacksWhileEngineAppliesBackpressure) {
    NApplication::ApplicationConfig config = MakeConfig();
    config.MaxActiveFrames = 1;

    auto engineFactory = std::make_unique<BlockingEngineFactory>();
    BlockingEngineFactory& blockingEngineFactory = *engineFactory;

    NApplication::NRuntime::FrameLoop frameLoop{config, std::move(engineFactory)};
    RecordingFrameLoopCallbacks callbacks{m_state.Events};

    frameLoop.Start();
    frameLoop.Step(callbacks);
    FinishFirstDrawGuard finishFirstDrawGuard{*blockingEngineFactory.Runtime};
    ASSERT_TRUE(PumpUntil(frameLoop, callbacks, [&] {
        return blockingEngineFactory.Runtime->WaitDrawCountAtLeast(1, 0ms);
    }));
    frameLoop.Step(callbacks);
    frameLoop.Step(callbacks);
    bool mainCommandRan = false;
    auto& executor = frameLoop.GetMainExecutor();
    auto completion = executor.Post(executor.GetGeneration(), [&] { mainCommandRan = true; });
    frameLoop.Step(callbacks);
    EXPECT_TRUE(mainCommandRan);
    EXPECT_EQ(completion.Wait(), NApplication::NRuntime::EMainCommandState::COMPLETED);

    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.update",
                      "user.post-update",
              }));

    blockingEngineFactory.Runtime->FinishFirstDraw();
    finishFirstDrawGuard.Release();
    EXPECT_TRUE(blockingEngineFactory.Runtime->WaitFirstDrawFinished(1s));

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (callbacks.Draws.load() < 2 && std::chrono::steady_clock::now() < deadline) {
        frameLoop.Step(callbacks);
        std::this_thread::yield();
    }

    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.update",
                      "user.post-update",
                      "user.update",
                      "user.post-update",
              }));
}

TEST_F(ApplicationTest, ObservesAsyncExtractionFailureWhileUpdateAdmissionIsClosed) {
    auto factory = std::make_unique<FailingAsyncExtractionFactory>();
    auto& factoryRef = *factory;
    NApplication::NRuntime::FrameLoop frameLoop{MakeConfig(), std::move(factory)};
    RecordingFrameLoopCallbacks callbacks{m_state.Events};
    frameLoop.Start();

    bool failed = false;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!failed && std::chrono::steady_clock::now() < deadline) {
        try {
            frameLoop.Step(callbacks);
        } catch (const NCommon::Exception&) {
            failed = true;
        }
        std::this_thread::yield();
    }

    EXPECT_TRUE(failed);
    EXPECT_EQ(factoryRef.Engine->GetState(), NEngine::EEngineState::STOPPING);
    ASSERT_TRUE(factoryRef.Engine->GetLastError().has_value());
    EXPECT_EQ(factoryRef.Engine->GetLastError()->Message, "Async extraction failed");
    EXPECT_EQ(factoryRef.Runtime->Updates.load(), 1);
    EXPECT_EQ(factoryRef.Runtime->Draws.load(), 0);
    EXPECT_EQ(CallbackEvents(m_state.Events), (std::vector<std::string>{"user.update", "user.post-update"}));
}

TEST_F(ApplicationTest, FastApplicationGetsBackpressureFromSlowWorkers) {
    NApplication::ApplicationConfig config = MakeConfig();
    config.MaxActiveFrames = 2;
    config.WorkerCount = 2;

    auto engineFactory = std::make_unique<BlockingEngineFactory>();
    BlockingEngineFactory& blockingEngineFactory = *engineFactory;

    NApplication::NRuntime::FrameLoop frameLoop{config, std::move(engineFactory)};
    RecordingFrameLoopCallbacks callbacks{m_state.Events};

    frameLoop.Start();
    frameLoop.Step(callbacks);
    FinishFirstDrawGuard finishFirstDrawGuard{*blockingEngineFactory.Runtime};
    ASSERT_TRUE(PumpUntil(frameLoop, callbacks, [&] {
        return blockingEngineFactory.Runtime->WaitDrawCountAtLeast(1, 0ms);
    }));

    ASSERT_TRUE(PumpUntil(frameLoop, callbacks, [&] { return callbacks.Draws == 2; }));

    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.update",
                      "user.post-update",
                      "user.update",
                      "user.post-update",
              }));

    blockingEngineFactory.Runtime->FinishFirstDraw();
    finishFirstDrawGuard.Release();
    EXPECT_TRUE(blockingEngineFactory.Runtime->WaitFirstDrawFinished(1s));
    EXPECT_TRUE(PumpUntil(frameLoop, callbacks, [&] {
        return blockingEngineFactory.Runtime->WaitDrawCountAtLeast(2, 0ms);
    }));

    ASSERT_TRUE(PumpUntil(frameLoop, callbacks, [&] { return callbacks.Draws == 3; }));

    EXPECT_EQ(CallbackEvents(m_state.Events),
              (std::vector<std::string>{
                      "user.update",
                      "user.post-update",
                      "user.update",
                      "user.post-update",
                      "user.update",
                      "user.post-update",
              }));
}

TEST_F(ApplicationTest, StopsEngineWhenUpdateThrowsAndCanRunAgain) {
    RecordingApplication application{MakeConfig(), m_state};
    application.ThrowFromUpdate = true;

    EXPECT_THROW(application.Run(), NCommon::Exception);

    application.ThrowFromUpdate = false;
    application.CloseFromUpdate = true;

    EXPECT_NO_THROW(application.Run());
}

TEST_F(ApplicationTest, StopsEngineWhenPostUpdateThrowsAndCanRunAgain) {
    RecordingApplication application{MakeConfig(), m_state};
    application.ThrowFromPostUpdate = true;

    EXPECT_THROW(application.Run(), NCommon::Exception);

    application.ThrowFromPostUpdate = false;
    application.CloseFromUpdate = true;

    EXPECT_NO_THROW(application.Run());
}

TEST_F(ApplicationTest, DestroysWindowAfterApplicationDestruction) {
    {
        RecordingApplication application{MakeConfig(), m_state};
        application.CloseFromUpdate = true;

        application.Run();
    }

    EXPECT_EQ(m_state.DestroyedCount, 1);
    EXPECT_EQ(m_state.Events.back(), "window.destroy");
}

TEST_F(ApplicationTest, MainCommandClosePrecedesFrameCallbacksAndSkipsPendingAcrossRestart) {
    using NApplication::NRuntime::EMainCommandState;
    using NApplication::NRuntime::MainCompletion;
    RecordingApplication application{MakeConfig(), m_state};
    auto& executor = NApplication::NRuntime::ApplicationAccess::GetMainExecutor(application);
    std::optional<MainCompletion> close;
    std::optional<MainCompletion> pending;
    m_state.EventAction = [&] {
        close = executor.Post(executor.GetGeneration(), [&] { application.RequestShutdown(); });
        pending = executor.Post(executor.GetGeneration(), [] { ADD_FAILURE() << "Pending command ran after close"; });
    };
    application.Run();
    ASSERT_TRUE(close.has_value());
    EXPECT_EQ(close->Wait(), EMainCommandState::COMPLETED);
    EXPECT_EQ(pending->Wait(), EMainCommandState::SKIPPED);
    EXPECT_EQ(CallbackEvents(m_state.Events), (std::vector<std::string>{"window.request-close", "user.close"}));
    const auto previous = executor.GetGeneration();
    m_state.ShouldClose = false;
    m_state.EventAction = [&] {
        auto stale = executor.Post(previous, [] { ADD_FAILURE() << "Previous Run command ran"; });
        EXPECT_EQ(stale.Wait(), EMainCommandState::SKIPPED);
        close = executor.Post(executor.GetGeneration(), [&] { application.RequestShutdown(); });
    };
    application.Run();
    EXPECT_GT(executor.GetGeneration(), previous);
    EXPECT_EQ(close->Wait(), EMainCommandState::COMPLETED);
}

TEST_F(ApplicationTest, EventWaitIsWokenByProducerWithoutDispatchingOnProducerThread) {
    FakeWindowEngine window{m_state};
    std::thread producer{[&] { window.WakeEventLoop(); }};
    producer.join();
    const auto start = std::chrono::steady_clock::now();
    window.WaitEvents(2s);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    EXPECT_GE(m_state.ProcessEventsCount, 1);
}

class MainWaitingRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    NApplication::NRuntime::MainExecutor* Executor = nullptr;
    std::promise<void> Queued;
    std::atomic<bool> Skipped{false};
    void Update(const NEngine::NRuntime::FrameContext&) override {
    }
    void Draw(const NEngine::NRuntime::FrameContext&) override {
        auto command = Executor->Post(Executor->GetGeneration(), [] { ADD_FAILURE(); });
        Queued.set_value();
        Skipped = command.Wait() == NApplication::NRuntime::EMainCommandState::SKIPPED;
    }
};

class MainWaitingFactory final: public NApplication::NRuntime::IEngineFactory {
public:
    MainWaitingRuntime* Runtime = nullptr;
    NEngine::Engine* Engine = nullptr;
    std::unique_ptr<NEngine::Engine> Create(NEngine::EngineConfig config) override {
        auto runtime = std::make_unique<MainWaitingRuntime>();
        Runtime = runtime.get();
        auto engine = NEngine::NRuntime::EngineFactory::Create(config, std::move(runtime));
        Engine = engine.get();
        return engine;
    }
};

TEST_F(ApplicationTest, StopSkipsMainCommandsBeforeJoiningSingleWorker) {
    auto factory = std::make_unique<MainWaitingFactory>();
    MainWaitingFactory& reference = *factory;
    auto config = MakeConfig();
    config.MaxActiveFrames = 1;
    NApplication::NRuntime::FrameLoop loop{config, std::move(factory)};
    reference.Runtime->Executor = &loop.GetMainExecutor();
    auto queued = reference.Runtime->Queued.get_future();
    RecordingFrameLoopCallbacks callbacks{m_state.Events};
    loop.Start();
    ASSERT_TRUE(PumpUntil(loop, callbacks, [&] { return callbacks.Draws == 1; }));
    EXPECT_EQ(queued.wait_for(2s), std::future_status::ready);
    EXPECT_FALSE(reference.Engine->TryBeginFrame().has_value());
    loop.Stop();
    EXPECT_TRUE(reference.Runtime->Skipped.load());
}

TEST_F(ApplicationTest, WindowCloseIsProcessedBetweenBoundedMainBatches) {
    using NApplication::NRuntime::ApplicationAccess;
    using NApplication::NRuntime::EMainCommandState;
    using NApplication::NRuntime::MainCompletion;
    using NApplication::NRuntime::MainExecutor;
    RecordingApplication application{MakeConfig(), m_state};
    MainExecutor& executor = ApplicationAccess::GetMainExecutor(application);
    std::vector<MainCompletion> commands;
    std::size_t ran = 0;
    m_state.EventAction = [&] {
        if (m_state.ProcessEventsCount == 1) {
            for (std::size_t index = 0; index < MainExecutor::DISPATCH_BATCH + 5; ++index) {
                commands.push_back(executor.Post(executor.GetGeneration(), [&] { ++ran; }));
            }
        } else {
            m_state.EmitCloseOnNextProcessEvents = true;
        }
    };
    application.Run();
    EXPECT_EQ(ran, MainExecutor::DISPATCH_BATCH);
    EXPECT_EQ(commands.back().Wait(), EMainCommandState::SKIPPED);
    EXPECT_EQ(m_state.ProcessEventsCount, 2);
}

class DispatchApplication final: public NApplication::Application {
public:
    using Application::Application;
    using Application::RunAsync;
    using Application::RunOnMainThread;
    std::function<void()> Update;

private:
    void OnUpdate() override {
        Update();
    }
};

class LoggingService final {
public:
    void Start(const NApplication::ServiceContext&) {
        Log.Start();
    }

    void Stop() {
        Log.Stop();
    }

    NLogging::Logger Log;
};

TEST_F(ApplicationTest, LoggingConfigurationSurvivesRunCancellationAndRestart) {
    using NLogging::ESeverity;

    std::mutex mutex;
    std::condition_variable_any stopped;
    std::atomic_bool jobStarted = false;
    std::optional<NCommon::Job<void>> job;
    DispatchApplication application{MakeConfig()};
    NLogging::Logger& logger = application.GetServices().Register<LoggingService>().Log;
    const std::shared_ptr<NLogging::RingLogSink> first = std::make_shared<NLogging::RingLogSink>(8);
    const std::shared_ptr<NLogging::RingLogSink> second = std::make_shared<NLogging::RingLogSink>(8);
    const NLogging::LogSinkId firstId = logger.RegisterSink(first);
    const NLogging::LogSinkId secondId = logger.RegisterSink(second, {.UseByDefault = false});
    logger.SetRoutingConfig({
            .Filter = {.MinimumSeverity = ESeverity::WARNING, .DisabledCategories = {}},
            .DefaultSinks = {{firstId}},
    });
    NTest::ExpectError(NCommon::EError::IO_ERROR, [&] {
        logger.AddSink(std::make_shared<NLogging::FileLogSink>(std::filesystem::temp_directory_path()));
    });

    application.Update = [&] {
        if (!job.has_value()) {
            EXPECT_FALSE(logger.Log(ESeverity::INFO, "app", "filtered"));
            EXPECT_TRUE(logger.Log(ESeverity::WARNING, "app", "first run"));
            job.emplace(application.RunAsync([&](const std::stop_token& token) {
                jobStarted.store(true);
                {
                    std::unique_lock lock(mutex);
                    stopped.wait(lock, token, [] { return false; });
                }
                EXPECT_TRUE(token.stop_requested());
                EXPECT_TRUE(logger.Log(ESeverity::ERROR, "app.job", "cancelled before service stop"));
            }));
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    m_state.EventAction = [&] {
        if (jobStarted.load()) {
            application.RequestShutdown();
        } else if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error{"Expected a logger test job to start"};
        }
    };
    application.Run();
    ASSERT_TRUE(job.has_value());
    const auto result = job->TryTake();
    ASSERT_TRUE(result.has_value());
    ASSERT_FALSE(result->has_value());
    EXPECT_EQ(result->error().Code, NCommon::EError::CANCELLED);
    EXPECT_EQ(logger.GetState(), NLogging::ELoggerState::SHUTDOWN);
    EXPECT_FALSE(logger.Log(ESeverity::FATAL, "app", "between runs"));

    logger.SetRoutingConfig({.DefaultSinks = {{secondId}}});
    m_state.ShouldClose = false;
    m_state.EventAction = {};
    application.Update = [&] {
        EXPECT_TRUE(logger.Log(ESeverity::INFO, "app", "second run"));
        application.RequestShutdown();
    };
    application.Run();

    const std::vector<NLogging::LogRecord> firstRecords = first->Snapshot();
    const std::vector<NLogging::LogRecord> secondRecords = second->Snapshot();
    ASSERT_EQ(firstRecords.size(), 2U);
    EXPECT_EQ(firstRecords[0].Message, "first run");
    EXPECT_EQ(firstRecords[1].Message, "cancelled before service stop");
    ASSERT_EQ(secondRecords.size(), 1U);
    EXPECT_EQ(secondRecords.front().Message, "second run");
    EXPECT_LT(firstRecords.back().Sequence, secondRecords.front().Sequence);
    EXPECT_EQ(logger.GetState(), NLogging::ELoggerState::SHUTDOWN);
}

TEST_F(ApplicationTest, WorkerUpdateMainHandoffAndInputSnapshotMatrix) {
    const auto mainThread = std::this_thread::get_id();
    for (std::size_t workers: {1U, 2U, 8U}) {
        for (std::size_t slots: {1U, 2U, 3U}) {
            m_state.ShouldClose = false;
            auto config = MakeConfig();
            config.WorkerCount = workers;
            config.MaxActiveFrames = slots;
            class SnapshotApplication final: public NApplication::Application {
            public:
                using Application::Application;
                std::thread::id MainThread;
                int Updates = 0;
                int Draws = 0;
                int Actions = 0;

            private:
                void OnUpdate() override {
                    EXPECT_NE(std::this_thread::get_id(), MainThread);
                    EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
                    const auto snapshot = GetInputSnapshot();
                    EXPECT_EQ(snapshot.Sequence, static_cast<std::uint64_t>(++Updates));
                    RunOnMainThread([this] {
                        EXPECT_EQ(std::this_thread::get_id(), MainThread);
                        ++Actions;
                    });
                    EXPECT_EQ(GetInputSnapshot().Sequence, snapshot.Sequence);
                    EXPECT_EQ(GetInputSnapshot().FramebufferSize.Width, snapshot.FramebufferSize.Width);
                }
                void OnPostUpdate() override {
                    EXPECT_NE(std::this_thread::get_id(), MainThread);
                    EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
                    EXPECT_EQ(GetInputSnapshot().Sequence, static_cast<std::uint64_t>(Updates));
                    RunOnMainThread([this] {
                        EXPECT_EQ(std::this_thread::get_id(), MainThread);
                        ++Actions;
                    });
                    EXPECT_EQ(++Draws, Updates);
                    if (Draws == 8) {
                        RequestShutdown();
                    }
                }
            } application{config};
            application.MainThread = mainThread;
            application.Run();
            EXPECT_EQ(application.Updates, 8);
            EXPECT_EQ(application.Draws, 8);
            EXPECT_EQ(application.Actions, 16);
        }
    }
}

template<typename Function>
concept MainDispatchable = requires(DispatchApplication& application, Function&& function) {
    application.RunOnMainThread(std::forward<Function>(function));
};

static_assert(MainDispatchable<decltype([] {})>);
static_assert(MainDispatchable<decltype([value = std::make_unique<int>(1)] { (void)value; })>);
static_assert(!MainDispatchable<decltype([] { return 1; })>);
static_assert(!MainDispatchable<int>);

TEST_F(ApplicationTest, MainDispatchDirectNestedFailureAndLifecycle) {
    DispatchApplication application{MakeConfig()};
    int calls = 0;
    EXPECT_THROW(application.RunOnMainThread([&] { ++calls; }), NCommon::Exception);
    auto& executor = NApplication::NRuntime::ApplicationAccess::GetMainExecutor(application);
    application.Update = [&] {
        application.RunOnMainThread([&] {
            EXPECT_EQ(executor.GetPendingCount(), 0U);
            ++calls;
            application.RunOnMainThread([value = std::make_unique<int>(2), &calls] { calls += *value; });
        });
        EXPECT_THROW(application.RunOnMainThread([] { throw std::runtime_error{"direct"}; }), std::runtime_error);
        application.RequestShutdown();
        application.RunOnMainThread([&] { ++calls; });
    };
    application.Run();
    application.RunOnMainThread([&] { ++calls; });
    EXPECT_EQ(calls, 3);
}

TEST_F(ApplicationTest, SingleWorkerMainDispatchIsSynchronousAndFailureReturnsToWorker) {
    auto config = MakeConfig();
    config.MaxActiveFrames = 1;
    DispatchApplication application{config};
    const std::thread::id mainThread = std::this_thread::get_id();
    std::optional<NCommon::Job<void>> job;
    int calls = 0;
    bool receivedFailure = false;
    application.Update = [&] {
        if (job) {
            if (job->IsReady()) {
                application.RequestShutdown();
            }
            return;
        }
        job.emplace(application.RunAsync([&] {
            EXPECT_NE(std::this_thread::get_id(), mainThread);
            application.RunOnMainThread([value = std::make_unique<int>(7), &calls, mainThread] {
                EXPECT_EQ(std::this_thread::get_id(), mainThread);
                calls += *value;
            });
            EXPECT_EQ(calls, 7);
            try {
                application.RunOnMainThread([] { throw std::runtime_error{"queued failure"}; });
            } catch (const std::runtime_error& error) {
                receivedFailure = std::string_view{error.what()} == "queued failure";
            }
            application.RunOnMainThread([&] { ++calls; });
        }));
    };
    application.Run();
    ASSERT_TRUE(job);
    const auto result = job->TryTake();
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->has_value());
    EXPECT_TRUE(receivedFailure);
    EXPECT_EQ(calls, 8);
}

TEST_F(ApplicationTest, PendingSynchronousDispatchSkipsBeforeSingleWorkerJoinAndDoesNotReplay) {
    DispatchApplication application{MakeConfig()};
    auto& executor = NApplication::NRuntime::ApplicationAccess::GetMainExecutor(application);
    std::jthread producer;
    std::atomic<int> actions{0};
    std::atomic<int> returned{0};
    m_state.EventAction = [&] {
        if (producer.joinable()) {
            return;
        }
        producer = std::jthread{[&] {
            application.RunOnMainThread([&] { ++actions; });
            ++returned;
            application.RunOnMainThread([&] { ++actions; });
            ++returned;
        }};
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (executor.GetPendingCount() == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        EXPECT_EQ(executor.GetPendingCount(), 1U);
        application.RequestShutdown();
    };
    application.Update = [] { ADD_FAILURE(); };
    application.Run();
    producer.join();
    EXPECT_EQ(actions.load(), 0);
    EXPECT_EQ(returned.load(), 2);
    m_state.EventAction = {};
    m_state.ShouldClose = false;
    application.Update = [&] {
        application.RunOnMainThread([&] { ++actions; });
        application.RequestShutdown();
    };
    application.Run();
    EXPECT_EQ(actions.load(), 1);
}

TEST_F(ApplicationTest, ConcurrentSynchronousDispatchAndStopReleaseAllCallers) {
    DispatchApplication application{MakeConfig()};
    std::vector<std::jthread> producers;
    std::atomic<int> returned{0};
    std::atomic<int> actions{0};
    std::atomic<int> affinityErrors{0};
    const std::thread::id mainThread = std::this_thread::get_id();
    application.Update = [&] {
        if (!producers.empty()) {
            return;
        }
        for (int producer = 0; producer < 8; ++producer) {
            producers.emplace_back([&] {
                for (int index = 0; index < 50; ++index) {
                    application.RunOnMainThread([&] {
                        if (std::this_thread::get_id() != mainThread) {
                            ++affinityErrors;
                        }
                        if (++actions == 20) {
                            application.RequestShutdown();
                        }
                    });
                    ++returned;
                }
            });
        }
    };
    application.Run();
    producers.clear();
    EXPECT_EQ(returned, 400);
    EXPECT_EQ(actions, 20);
    EXPECT_EQ(affinityErrors, 0);
}

} // namespace

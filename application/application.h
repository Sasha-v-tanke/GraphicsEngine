#pragma once

#include <atomic>
#include <concepts>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

#include <GraphicsEngine/application/application_config.h>
#include <GraphicsEngine/application/frame_diagnostics.h>
#include <GraphicsEngine/application/service_manager.h>
#include <GraphicsEngine/application/view_registry.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>
#include <GraphicsEngine/lib/thread/job.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/window/window_size.h>

namespace NWindow {

class Window;
class WindowRuntime;

} // namespace NWindow

namespace NApplication::NRuntime {

class FrameLoop;
class ApplicationAccess;

} // namespace NApplication::NRuntime

namespace NApplication {

struct InputSnapshot {
    NWindow::WindowSize WindowSize;
    NWindow::WindowSize FramebufferSize;
    std::uint64_t Sequence = 0;
};

// Owns Window and Engine runtime subsystems while the caller owns the outer main loop thread.
class Application: public NCommon::NonTransferable {
public:
    // Constructs Window first, then frame runtime. Throws if the configured window/runtime cannot be created.
    explicit Application(const ApplicationConfig& config);

    // Stops Engine work before destroying Window. Must run on the same application thread that created the object.
    virtual ~Application();

    // Runs until shutdown is requested. It may be called again after returning; re-entering while active is invalid.
    // Exceptions from callbacks or runtime checkpoints stop Engine work and propagate to the caller.
    void Run();

    // Requests close through the owned Window. OnClose is emitted by Window close semantics, not by this call directly.
    void RequestShutdown();

    [[nodiscard]] FrameDiagnostics GetFrameDiagnostics() const;

    [[nodiscard]] bool IsShutdownRequested() const;

    // Application-scoped objects remain stable across Run and Scene changes. Per-service affinity applies.
    [[nodiscard]] ServiceManager& GetServices() noexcept;
    [[nodiscard]] const ServiceManager& GetServices() const noexcept;
    [[nodiscard]] NScene::SceneManager& GetScenes();
    [[nodiscard]] const NScene::SceneManager& GetScenes() const;
    [[nodiscard]] NResources::ResourceManager& GetResources();
    [[nodiscard]] const NResources::ResourceManager& GetResources() const;
    [[nodiscard]] ViewHandle GetMainWindowView() const;
    // Owner-thread, before Run. Runtime scene/view publication is a separate phase-owned integration.
    void BindCamera(ViewHandle view, NScene::SceneHandle scene, NEcs::EntityReference camera);
    // Thread-safe requests are published on the owner only after a frame slot is reserved.
    void RequestSceneActivation(NScene::SceneHandle scene);
    void RequestSceneDeactivation();
    void RequestSceneUnload(NScene::SceneHandle scene);
    void RequestCameraBinding(ViewHandle view, NScene::SceneHandle scene, NEcs::EntityReference camera);
    void RequestCameraUnbinding(ViewHandle view);

protected:
    // Synchronously invokes short void work on the application thread; nested main calls run directly.
    // Before the first Run throws INVALID_STATE. During/after Stop, pending work may silently skip.
    // Callback exceptions propagate to the caller. Keep this object alive and hold no locks needed by the action.
    // Affinity does not grant ECS access. A running action cannot be preempted.
    template<typename Function>
        requires(std::move_constructible<std::decay_t<Function>> && std::invocable<Function&> &&
                 std::is_void_v<std::invoke_result_t<Function&>>)
    void RunOnMainThread(Function&& function) {
        // The synchronous completion keeps this borrowed callable alive until invocation or skip is final.
        auto invoke = [&function] { std::invoke(function); };
        RunOnMainThreadImpl(std::addressof(invoke),
                            [](void* context) { (*static_cast<decltype(invoke)*>(context))(); });
    }

    // Starts frame-independent work on TaskSystem. No implicit World/frame access or main-thread affinity.
    // Available during Run only; submission failure throws synchronously. TryTake never waits.
    // Stop cancels queued work, requests cooperative stop, then drains. Captures must outlive completion.
    // Dropping Job does not cancel. An optional stop_token parameter enables cooperative cancellation.
    // Jobs share worker CPU with frames and must not block waiting for work on the same pool.
    template<NCommon::UserJobFunction Function>
    [[nodiscard]] auto RunAsync(Function&& function) {
        return NCommon::NJobInternal::JobFactory::Run(
                [this](const std::shared_ptr<NCommon::NJobInternal::JobControl>& job) { SubmitUserJob(job); },
                std::forward<Function>(function));
    }

    // Consumes a lazy coroutine and schedules it as frame-independent work on TaskSystem.
    // Admission, cancellation, retained result and capture lifetimes follow RunAsync.
    template<typename T>
    [[nodiscard]] NCommon::Job<T> Spawn(NCommon::UserTask<T>&& task) {
        return NCommon::NJobInternal::JobFactory::Spawn(
                [this](const std::shared_ptr<NCommon::NJobInternal::JobControl>& job) { SubmitUserJob(job); },
                std::move(task));
    }

    // Immutable through OnUpdate and OnPostUpdate; copied on main immediately before frame publication.
    [[nodiscard]] const InputSnapshot& GetInputSnapshot() const noexcept {
        return m_input;
    }

    // Frame-bound worker callback. Window access goes through RunOnMainThread.
    // Event callbacks may run concurrently; publish custom input through your own snapshot/synchronization.
    virtual void OnUpdate();

    // Frame-bound worker callback after all Engine Update work, before structural commit and Extract.
    // Mutable World access is exclusive with other frame phases; detached writes must not escape this callback.
    // Window access goes through RunOnMainThread. Exceptions cancel commit/Extract and propagate from Run.
    virtual void OnPostUpdate();

    // Window callbacks are delivered on the application thread during event processing.
    virtual void OnResize(NWindow::WindowSize size);

    virtual void OnFramebufferResize(NWindow::WindowSize size);

    virtual void OnClose();

    // Main-thread-only access, including reads. Worker callbacks must use RunOnMainThread.
    [[nodiscard]] NWindow::Window& GetWindow() noexcept;

    [[nodiscard]] const NWindow::Window& GetWindow() const noexcept;

private:
    friend class NRuntime::ApplicationAccess;
    class ApplicationWindow;
    class FrameLoopCallbacks;

    void RunFrame();

    void SubmitUserJob(const std::shared_ptr<NCommon::NJobInternal::JobControl>& job);

    void RunOnMainThreadImpl(void* context, void (*invoke)(void*));
    void PublishSceneRequests(NScene::SceneManager& scenes);

    struct SceneRequest {
        enum class EAction {
            ACTIVATE,
            DEACTIVATE,
            UNLOAD,
            BIND_CAMERA,
            UNBIND_CAMERA,
        } Action = EAction::DEACTIVATE;
        NScene::SceneHandle Scene;
        ViewHandle View;
        NEcs::EntityReference Camera;
    };

private:
    const std::thread::id m_applicationThread = std::this_thread::get_id();
    bool m_hasPresentation = false;
    bool m_gameMode = false;
    bool m_hasCompletedRun = false;
    bool m_running = false;
    std::atomic_bool m_shutdownRequested = false;
    InputSnapshot m_input;
    std::unique_ptr<FrameLoopCallbacks> m_callbacks;
    std::unique_ptr<NWindow::WindowRuntime> m_windowRuntime;
    std::unique_ptr<NWindow::Window> m_window;
    std::unique_ptr<ServiceManager> m_services;
    std::unique_ptr<NRuntime::FrameLoop> m_frameLoop;
    std::mutex m_sceneRequestMutex;
    std::deque<SceneRequest> m_sceneRequests;
};

} // namespace NApplication

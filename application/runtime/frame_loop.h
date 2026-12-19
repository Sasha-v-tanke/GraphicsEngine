#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include <application/application_config.h>
#include <application/frame_diagnostics.h>
#include <application/runtime/engine_factory.h>
#include <application/runtime/main_executor.h>
#include <application/view_registry.h>
#include <engine/engine.h>
#include <graphics/graphics.h>
#include <lib/thread/job_control.h>
#include <resources/resource_manager.h>
#include <scene/scene_manager.h>

namespace NApplication::NRuntime {

class PresentationRuntime;
class IGameOutput;

class IFrameLoopCallbacks {
public:
    virtual ~IFrameLoopCallbacks() = default;

    virtual void CaptureInput() {
    }

    virtual void OnUpdate() = 0;

    virtual void OnPostUpdate() = 0;
    [[nodiscard]] virtual bool IsShutdownRequested() const {
        return false;
    }
};

class FrameLoop final: public NCommon::NonTransferable {
public:
    explicit FrameLoop(const ApplicationConfig& config);

    FrameLoop(const ApplicationConfig& config, std::unique_ptr<IEngineFactory> engineFactory);

    FrameLoop(const ApplicationConfig& config, std::unique_ptr<NGraphics::Graphics> graphics);
    FrameLoop(const ApplicationConfig& config,
              NScene::SceneManager& scenes,
              NResources::ResourceManager& resources,
              std::unique_ptr<IGameOutput> output,
              std::function<void(NScene::SceneManager&)> publish = {},
              std::function<ViewRegistry::CapturedView(const NScene::SceneManager&)> captureView = {});
    void PumpPresentation(int width, int height);
    [[nodiscard]] FrameDiagnostics GetDiagnostics() const;

    ~FrameLoop();

    void Start(MainExecutor::Wakeup wakeup = {});
    void SetAdmissionGate(std::mutex& mutex, std::atomic_bool& shutdownRequested) noexcept;
    [[nodiscard]] MainExecutor& GetMainExecutor() noexcept {
        return m_mainExecutor;
    }

    void Stop() noexcept;
    void CheckRestart();
    void SubmitUserJob(const std::shared_ptr<NCommon::NJobInternal::JobControl>& job);
    void CheckError() const;

    // Callbacks must remain alive until Stop has drained their worker invocations.
    bool Step(IFrameLoopCallbacks& callbacks);
    void WaitForProgress() const;

    void EngineUpdateCheckpoint();

    void EngineDrawCheckpoint();

private:
    class EngineStopGuard;

    [[nodiscard]] std::optional<NEngine::FrameKey> ReserveEngineFrame(NEngine::Engine& engine);
    [[nodiscard]] std::optional<NEngine::FrameKey> TryBeginFrame();
    [[nodiscard]] bool IsAdmissionClosed() const noexcept;

    enum class EFrameCheckpoint {
        READY_FOR_USER_UPDATE,
        WAITING_ENGINE_UPDATE,
        READY_FOR_ENGINE_DRAW,
        WAITING_ENGINE_DRAW,
    };

private:
    MainExecutor m_mainExecutor;
    std::unique_ptr<PresentationRuntime> m_gamePresentation;
    std::unique_ptr<IEngineFactory> m_engineFactory;
    std::unique_ptr<NEngine::Engine> m_engine;
    PresentationRuntime* m_presentation = nullptr;
    EFrameCheckpoint m_frameCheckpoint = EFrameCheckpoint::READY_FOR_USER_UPDATE;
    std::optional<NEngine::FrameKey> m_reservedFrame;
    std::uint64_t m_progressVersion = 0;
    std::mutex* m_admissionMutex = nullptr;
    std::atomic_bool* m_shutdownRequested = nullptr;
};

} // namespace NApplication::NRuntime

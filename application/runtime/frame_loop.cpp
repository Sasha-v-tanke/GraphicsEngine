#include "frame_loop.h"

#include <chrono>
#include <memory>
#include <utility>

#include <application/runtime/game_frame_bridge.h>
#include <application/runtime/presentation_runtime.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NApplication::NRuntime {

class FrameLoop::EngineStopGuard final {
public:
    explicit EngineStopGuard(NEngine::Engine& engine) noexcept
        : m_engine(engine) {
    }

    ~EngineStopGuard() {
        m_engine.Stop();
    }

    EngineStopGuard(const EngineStopGuard&) = delete;
    EngineStopGuard& operator=(const EngineStopGuard&) = delete;

private:
    NEngine::Engine& m_engine;
};

FrameLoop::FrameLoop(const ApplicationConfig& config)
    : FrameLoop(config, std::make_unique<DefaultEngineFactory>()) {
}

FrameLoop::FrameLoop(const ApplicationConfig& config, std::unique_ptr<IEngineFactory> engineFactory)
    : m_engineFactory(std::move(engineFactory))
    , m_engine([this, &config] {
        if (m_engineFactory == nullptr) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Application engine factory is null");
        }

        return CreateEngine(*m_engineFactory,
                            NEngine::EngineConfig{
                                    .MaxActiveFrames = config.MaxActiveFrames,
                                    .WorkerCount = config.WorkerCount,
                            });
    }()) {
}

FrameLoop::FrameLoop(const ApplicationConfig& config, std::unique_ptr<NGraphics::Graphics> graphics) {
    auto runtime = std::make_unique<PresentationRuntime>(std::move(graphics));
    m_presentation = runtime.get();
    m_engine = NEngine::NRuntime::EngineFactory::Create(
            {.MaxActiveFrames = config.MaxActiveFrames, .WorkerCount = config.WorkerCount},
            std::move(runtime));
}

FrameLoop::FrameLoop(const ApplicationConfig& config,
                     NScene::SceneManager& scenes,
                     NResources::ResourceManager& resources,
                     std::unique_ptr<IGameOutput> output,
                     std::function<void(NScene::SceneManager&)> publish,
                     std::function<ViewRegistry::CapturedView(const NScene::SceneManager&)> captureView)
    : m_gamePresentation(std::make_unique<PresentationRuntime>(std::move(output))) {
    auto* presentation = m_gamePresentation.get();
    m_engineFactory = std::make_unique<GameFrameBridge>(
            scenes,
            resources,
            [presentation](const auto& frame, const auto&, const auto& world, const auto& plan) {
                presentation->Consume(frame, world, plan);
            },
            std::move(publish),
            [presentation] { presentation->Drain(); },
            std::move(captureView),
            [presentation](const auto& frame, const auto&, const auto& world, const auto& plan, const auto& view) {
                presentation->Consume(frame, world, plan, view);
            },
            [this](NEngine::Engine& engine) { return ReserveEngineFrame(engine); });
    m_engine = CreateEngine(*m_engineFactory,
                            {.MaxActiveFrames = config.MaxActiveFrames, .WorkerCount = config.WorkerCount});
    m_presentation = presentation;
}

void FrameLoop::PumpPresentation(int width, int height) {
    if (m_presentation) {
        m_presentation->Pump(width, height);
    }
}

FrameDiagnostics FrameLoop::GetDiagnostics() const {
    auto diagnostics = m_presentation ? m_presentation->GetDiagnostics() : FrameDiagnostics{};
    const auto recycled = m_engine->GetGpuRecycledFrameCount();
    diagnostics.Recycled = recycled >= diagnostics.Abandoned ? recycled - diagnostics.Abandoned : 0;
    return diagnostics;
}

FrameLoop::~FrameLoop() {
    Stop();
}

void FrameLoop::Start(MainExecutor::Wakeup wakeup) {
    m_engine->SetProgressWakeup([wakeup] {
        if (wakeup.Notify) {
            wakeup.Notify(wakeup.Context);
        }
    });
    m_mainExecutor.Start(wakeup);
    try {
        if (m_presentation) {
            m_presentation->Start();
        }
        m_engine->Start();
        m_reservedFrame.reset();
        m_frameCheckpoint = EFrameCheckpoint::READY_FOR_USER_UPDATE;
    } catch (...) {
        m_mainExecutor.Stop();
        if (m_presentation) {
            m_presentation->Drain();
        }
        throw;
    }
}

void FrameLoop::SetAdmissionGate(std::mutex& mutex, std::atomic_bool& shutdownRequested) noexcept {
    m_admissionMutex = &mutex;
    m_shutdownRequested = &shutdownRequested;
}

bool FrameLoop::IsAdmissionClosed() const noexcept {
    return m_shutdownRequested != nullptr && m_shutdownRequested->load();
}

std::optional<NEngine::FrameKey> FrameLoop::ReserveEngineFrame(NEngine::Engine& engine) {
    if (m_admissionMutex != nullptr) {
        std::lock_guard lock{*m_admissionMutex};
        if (IsAdmissionClosed()) {
            return {};
        }
        return engine.TryBeginFrame();
    }
    return engine.TryBeginFrame();
}

std::optional<NEngine::FrameKey> FrameLoop::TryBeginFrame() {
    if (m_gamePresentation) {
        return m_engineFactory->TryBeginFrame(*m_engine);
    }
    if (m_admissionMutex != nullptr) {
        std::lock_guard lock{*m_admissionMutex};
        if (IsAdmissionClosed()) {
            return {};
        }
        return m_engineFactory ? m_engineFactory->TryBeginFrame(*m_engine) : m_engine->TryBeginFrame();
    }
    return m_engineFactory ? m_engineFactory->TryBeginFrame(*m_engine) : m_engine->TryBeginFrame();
}

void FrameLoop::SubmitUserJob(const std::shared_ptr<NCommon::NJobInternal::JobControl>& job) {
    m_engine->SubmitUserJob(job);
}

void FrameLoop::CheckRestart() {
    if (m_presentation) {
        m_presentation->CheckRestart();
    }
}

void FrameLoop::Stop() noexcept {
    m_mainExecutor.Stop();
    if (m_engine != nullptr) {
        m_engine->Stop();
        m_reservedFrame.reset();
    }
    if (m_gamePresentation) {
        m_gamePresentation->Drain();
    }
}

void FrameLoop::CheckError() const {
    if (const auto error = m_engine->GetLastError()) {
        GRAPHICS_ENGINE_THROW(error->Code, "{}", error->Message);
    }
}

bool FrameLoop::Step(IFrameLoopCallbacks& callbacks) {
    m_progressVersion = m_engine->GetProgressVersion();
    CheckError();
    bool progressed = m_mainExecutor.Drain() != 0;
    if (callbacks.IsShutdownRequested()) {
        return progressed;
    }
    if (m_frameCheckpoint == EFrameCheckpoint::READY_FOR_USER_UPDATE) {
        m_reservedFrame = TryBeginFrame();
        if (!m_reservedFrame) {
            return progressed;
        }
        m_frameCheckpoint = EFrameCheckpoint::WAITING_ENGINE_UPDATE;
        bool shouldAbort = false;
        try {
            std::unique_lock<std::mutex> admissionLock;
            if (m_admissionMutex != nullptr) {
                admissionLock = std::unique_lock<std::mutex>{*m_admissionMutex};
            }
            if (IsAdmissionClosed()) {
                shouldAbort = true;
            } else {
                callbacks.CaptureInput();
                if (!NEngine::NRuntime::EngineFactory::BindUserPostUpdate(
                            *m_engine,
                            *m_reservedFrame,
                            std::make_shared<NEngine::NRuntime::UserPostUpdate>(&callbacks, [](void* target) {
                                static_cast<IFrameLoopCallbacks*>(target)->OnPostUpdate();
                            }))) {
                    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Frame post-update admission failed");
                }
                if (!m_engine->ScheduleUserUpdate(*m_reservedFrame, [&callbacks] { callbacks.OnUpdate(); })) {
                    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Frame user update admission failed");
                }
                progressed = true;
            }
        } catch (...) {
            if (m_engineFactory) {
                (void)m_engineFactory->AbortFrame(*m_engine, *m_reservedFrame);
            } else {
                (void)m_engine->AbortFrame(*m_reservedFrame);
            }
            m_reservedFrame.reset();
            m_frameCheckpoint = EFrameCheckpoint::READY_FOR_USER_UPDATE;
            throw;
        }
        if (shouldAbort) {
            if (m_engineFactory) {
                (void)m_engineFactory->AbortFrame(*m_engine, *m_reservedFrame);
            } else {
                (void)m_engine->AbortFrame(*m_reservedFrame);
            }
            m_reservedFrame.reset();
            m_frameCheckpoint = EFrameCheckpoint::READY_FOR_USER_UPDATE;
            return progressed;
        }
    }

    if (m_frameCheckpoint == EFrameCheckpoint::WAITING_ENGINE_UPDATE) {
        EngineUpdateCheckpoint();
        if (m_frameCheckpoint == EFrameCheckpoint::WAITING_ENGINE_UPDATE) {
            return progressed;
        }
    }

    if (m_frameCheckpoint == EFrameCheckpoint::READY_FOR_ENGINE_DRAW) {
        m_frameCheckpoint = EFrameCheckpoint::WAITING_ENGINE_DRAW;
    }

    if (m_frameCheckpoint == EFrameCheckpoint::WAITING_ENGINE_DRAW) {
        const EFrameCheckpoint before = m_frameCheckpoint;
        EngineDrawCheckpoint();
        progressed = progressed || before != m_frameCheckpoint;
    }
    return progressed;
}

void FrameLoop::WaitForProgress() const {
    // CPU-only internal callers may wait on Engine notifications. The Application event loop instead waits on Window
    // with this same maintenance bound so both native events and main-command publication can wake it immediately.
    m_engine->WaitForProgress(m_progressVersion, std::chrono::milliseconds{8});
}

void FrameLoop::EngineUpdateCheckpoint() {
    if (m_frameCheckpoint != EFrameCheckpoint::WAITING_ENGINE_UPDATE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Application update checkpoint is out of order");
    }

    if (m_reservedFrame && m_engine->IsUpdateComplete(*m_reservedFrame)) {
        m_frameCheckpoint = EFrameCheckpoint::READY_FOR_ENGINE_DRAW;
    }
}

void FrameLoop::EngineDrawCheckpoint() {
    if (m_frameCheckpoint != EFrameCheckpoint::WAITING_ENGINE_DRAW) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Application draw checkpoint is out of order");
    }

    if (m_engine->Draw()) {
        m_reservedFrame.reset();
        m_frameCheckpoint = EFrameCheckpoint::READY_FOR_USER_UPDATE;
    }
}

} // namespace NApplication::NRuntime

#pragma once

#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

#include <application/frame_diagnostics.h>
#include <application/runtime/game_output.h>
#include <engine/runtime/frame_runtime.h>
#include <graphics/graphics.h>

namespace NApplication::NRuntime {

// Draw publishes bounded frame intents from workers. Only Pump/Drain touch Graphics, on the application thread.
class PresentationRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    explicit PresentationRuntime(std::unique_ptr<NGraphics::Graphics> graphics);
    explicit PresentationRuntime(std::unique_ptr<IGameOutput> output);
    void Consume(const NEngine::NRuntime::FrameContext& frame,
                 const NRenderer::RenderWorld& world,
                 const NRenderer::RenderPlan& plan);
    void Consume(const NEngine::NRuntime::FrameContext& frame,
                 const NRenderer::RenderWorld& world,
                 const NRenderer::RenderPlan& plan,
                 const ViewSnapshot& view);
    void Update(const NEngine::NRuntime::FrameContext&) override {
    }
    void Draw(const NEngine::NRuntime::FrameContext& frame) override;
    void Pump(int width, int height);
    void Drain() noexcept override;
    void Start();
    void CheckRestart();
    [[nodiscard]] FrameDiagnostics GetDiagnostics();

private:
    struct PendingFrame {
        NGraphics::FrameSubmission Submission;
        std::promise<void> Promise;
        NGraphics::CompletionSet Completion;
        std::exception_ptr Failure = {};
        const NRenderer::RenderWorld* World = nullptr;
        const NRenderer::RenderPlan* Plan = nullptr;
        std::optional<ViewSnapshot> View;
    };
    void Enqueue(const NEngine::NRuntime::FrameContext& frame,
                 const NRenderer::RenderWorld* world,
                 const NRenderer::RenderPlan* plan,
                 const ViewSnapshot* view = nullptr);
    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(PendingFrame& frame) const;
    [[nodiscard]] std::exception_ptr CompletePending();
    void DrainPending();
    void FinishSubmitted(PendingFrame& frame, const std::exception_ptr& completionFailure);

    std::unique_ptr<NGraphics::Graphics> m_graphics;
    std::unique_ptr<IGameOutput> m_gameOutput;
    std::mutex m_mutex;
    std::map<std::uint64_t, std::unique_ptr<PendingFrame>> m_queued;
    std::deque<std::unique_ptr<PendingFrame>> m_submitted;
    std::uint64_t m_nextFrameIndex = 0;
    std::optional<std::uint64_t> m_lastDiagnosticFrame;
    bool m_stopping = false;
    FrameDiagnostics m_diagnostics;
    const std::exception_ptr m_completionFailure;
    std::exception_ptr m_failure;
};
} // namespace NApplication::NRuntime

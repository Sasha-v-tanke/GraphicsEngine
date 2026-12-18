#include "presentation_runtime.h"

#include <chrono>
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include <graphics/backend/completion_access.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NApplication::NRuntime {
namespace {

std::exception_ptr MakeCompletionFailure() noexcept {
    try {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "GPU frame completion failed");
    } catch (...) {
        return std::current_exception();
    }
}

} // namespace

PresentationRuntime::PresentationRuntime(std::unique_ptr<NGraphics::Graphics> graphics)
    : m_graphics(std::move(graphics))
    , m_completionFailure(MakeCompletionFailure()) {
    if (!m_graphics) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Presentation Graphics is null");
    }
}

PresentationRuntime::PresentationRuntime(std::unique_ptr<IGameOutput> output)
    : m_gameOutput(std::move(output))
    , m_completionFailure(MakeCompletionFailure()) {
    if (!m_gameOutput) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Game output is null");
    }
}

void PresentationRuntime::Start() {
    std::lock_guard lock{m_mutex};
    if (m_failure) {
        std::rethrow_exception(m_failure);
    }
    if (m_gameOutput) {
        m_gameOutput->Start();
    }
    m_stopping = false;
    m_nextFrameIndex = 0;
    m_lastDiagnosticFrame.reset();
    m_diagnostics = {};
}

void PresentationRuntime::CheckRestart() {
    std::lock_guard lock{m_mutex};
    if (m_failure) {
        std::rethrow_exception(m_failure);
    }
}

void PresentationRuntime::Draw(const NEngine::NRuntime::FrameContext& frame) {
    Enqueue(frame, nullptr, nullptr);
}

void PresentationRuntime::Consume(const NEngine::NRuntime::FrameContext& frame,
                                  const NRenderer::RenderWorld& world,
                                  const NRenderer::RenderPlan& plan) {
    Enqueue(frame, &world, &plan);
}

void PresentationRuntime::Consume(const NEngine::NRuntime::FrameContext& frame,
                                  const NRenderer::RenderWorld& world,
                                  const NRenderer::RenderPlan& plan,
                                  const ViewSnapshot& view) {
    Enqueue(frame, &world, &plan, &view);
}

void PresentationRuntime::Enqueue(const NEngine::NRuntime::FrameContext& frame,
                                  const NRenderer::RenderWorld* world,
                                  const NRenderer::RenderPlan* plan,
                                  const ViewSnapshot* view) {
    auto pending = std::make_unique<PendingFrame>();
    pending->World = world;
    pending->Plan = plan;
    if (view != nullptr) {
        pending->View = *view;
    }
    pending->Submission.FrameIndex = frame.GetFrame().GetFrameIndex();
    pending->Submission.FrameSlotIndex = frame.GetFrame().GetSlotIndex();
    const auto future = pending->Promise.get_future().share();
    std::lock_guard lock{m_mutex};
    if (m_stopping) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Presentation admission is closed");
    }
    const auto [it, inserted] = m_queued.emplace(pending->Submission.FrameIndex, std::move(pending));
    if (!inserted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Duplicate presentation frame");
    }
    // Before publication to Pump: an error after native submit cannot make Engine recycle the slot.
    try {
        frame.RegisterGpuCompletion(future);
    } catch (...) {
        m_queued.erase(it);
        throw;
    }
    if (it->second->View) {
        if (!m_lastDiagnosticFrame || *m_lastDiagnosticFrame <= it->second->Submission.FrameIndex) {
            m_lastDiagnosticFrame = it->second->Submission.FrameIndex;
            m_diagnostics.LastViewDiagnostic = it->second->View->GetDiagnostic();
        }
        if (!it->second->View->GetCamera()) {
            ++m_diagnostics.ClearOnly;
        }
    }
}

void PresentationRuntime::FinishSubmitted(PendingFrame& frame, const std::exception_ptr& completionFailure) {
    if (frame.Failure || completionFailure) {
        frame.Promise.set_exception(frame.Failure ? frame.Failure : completionFailure);
    } else {
        frame.Promise.set_value();
    }
    if (!completionFailure) {
        ++m_diagnostics.Completed;
    }
}

NGraphics::ECompletionStatus PresentationRuntime::GetCompletionStatus(PendingFrame& frame) const {
    try {
        return m_gameOutput ? m_gameOutput->GetCompletionStatus(frame.Completion)
                            : m_graphics->GetCompletionStatus(frame.Completion);
    } catch (...) {
        if (!frame.Failure) {
            frame.Failure = std::current_exception();
        }
        throw;
    }
}

std::exception_ptr PresentationRuntime::CompletePending() {
    std::exception_ptr failure;
    for (auto it = m_submitted.begin(); it != m_submitted.end();) {
        PendingFrame& frame = **it;
        const NGraphics::ECompletionStatus status = GetCompletionStatus(frame);
        if (status == NGraphics::ECompletionStatus::PENDING) {
            ++it;
            continue;
        }
        const std::exception_ptr terminalFailure =
                status == NGraphics::ECompletionStatus::FAILED ? m_completionFailure : nullptr;
        FinishSubmitted(frame, terminalFailure);
        it = m_submitted.erase(it);
        if (!failure) {
            failure = terminalFailure;
        }
    }
    return failure;
}

void PresentationRuntime::Pump(int width, int height) {
    std::lock_guard lock{m_mutex};
    try {
        if (const std::exception_ptr failure = CompletePending()) {
            std::rethrow_exception(failure);
        }
        if (m_stopping) {
            return;
        }
        if (m_gameOutput) {
            m_gameOutput->SetPresentationSize(width, height);
        } else {
            m_graphics->SetPresentationSize(width, height);
        }
        const auto it = m_queued.find(m_nextFrameIndex);
        if (it == m_queued.end()) {
            return;
        }
        // Reserve the destination before submit; no allocation is allowed to lose an accepted completion.
        m_submitted.push_back(nullptr);
        NGraphics::FrameSubmissionSetResult result;
        try {
            result = m_gameOutput ? (it->second->View ? m_gameOutput->TrySubmit(*it->second->World,
                                                                                *it->second->Plan,
                                                                                it->second->View->GetSelection())
                                                      : m_gameOutput->TrySubmit(*it->second->World, *it->second->Plan))
                                  : m_graphics->TrySubmitFrameSet(it->second->Submission);
        } catch (...) {
            m_submitted.pop_back();
            it->second->Failure = std::current_exception();
            throw;
        }
        if (result.Status == NGraphics::EFrameSubmissionStatus::FAILED && !result.Failure) {
            result.Failure = m_completionFailure;
        }
        if (result.Completion.GetPoints().empty()) {
            m_submitted.pop_back();
            if (result.Failure) {
                it->second->Failure = result.Failure;
                std::rethrow_exception(it->second->Failure);
            }
            return;
        }
        it->second->Completion = std::move(result.Completion);
        it->second->Failure = result.Failure;
        m_submitted.back() = std::move(it->second);
        m_queued.erase(it);
        ++m_nextFrameIndex;
        ++m_diagnostics.Submitted;
        if (result.Failure) {
            std::rethrow_exception(result.Failure);
        }
    } catch (...) {
        m_stopping = true;
        if (!m_failure) {
            m_failure = std::current_exception();
        }
        // Submitted promises remain pending until actual GPU completion (or fatal device failure in Drain).
        throw;
    }
}

FrameDiagnostics PresentationRuntime::GetDiagnostics() {
    std::lock_guard lock{m_mutex};
    return m_diagnostics;
}

void PresentationRuntime::DrainPending() {
    for (auto it = m_submitted.begin(); it != m_submitted.end();) {
        PendingFrame& frame = **it;
        NGraphics::ESubmissionDrainStatus proof = NGraphics::ESubmissionDrainStatus::UNCONFIRMED;
        try {
            proof = m_gameOutput ? m_gameOutput->DrainSubmissions(frame.Completion)
                                 : NGraphics::NBackend::CompletionAccess::Drain(*m_graphics, frame.Completion);
        } catch (...) {
            // Keep the frame and its uses when the owner cannot prove a safe drain.
        }
        if (proof == NGraphics::ESubmissionDrainStatus::UNCONFIRMED) {
            ++it;
            continue;
        }

        NGraphics::ECompletionStatus status = NGraphics::ECompletionStatus::FAILED;
        if (proof == NGraphics::ESubmissionDrainStatus::DRAINED) {
            try {
                status = GetCompletionStatus(frame);
            } catch (...) {
                // The drain proved retirement safety even if the status cannot be read.
            }
        }
        const std::exception_ptr failure =
                status == NGraphics::ECompletionStatus::SUCCEEDED ? nullptr : m_completionFailure;
        if (failure && !m_failure) {
            m_failure = frame.Failure ? frame.Failure : failure;
        }
        FinishSubmitted(frame, failure);
        it = m_submitted.erase(it);
    }
}

void PresentationRuntime::Drain() noexcept {
    std::lock_guard lock{m_mutex};
    m_stopping = true;
    // CPU producers have joined. Only unaccepted intents may be canceled.
    for (auto& [_, frame]: m_queued) {
        if (frame->Failure) {
            frame->Promise.set_exception(frame->Failure);
        } else {
            // Shutdown cancels this CPU-only intent. It is excluded from GPU recycle diagnostics.
            frame->Promise.set_value();
        }
        ++m_diagnostics.Abandoned;
    }
    m_queued.clear();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!m_submitted.empty()) {
        bool hasQueryFailure = false;
        try {
            if (const std::exception_ptr failure = CompletePending(); failure && !m_failure) {
                m_failure = failure;
            }
        } catch (...) {
            hasQueryFailure = true;
        }
        if (!m_submitted.empty() && (hasQueryFailure || std::chrono::steady_clock::now() >= deadline)) {
            DrainPending();
        }
        if (!m_submitted.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    if (m_gameOutput) {
        m_gameOutput->Stop();
    }
}
} // namespace NApplication::NRuntime

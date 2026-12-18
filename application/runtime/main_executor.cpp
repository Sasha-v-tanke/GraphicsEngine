#include "main_executor.h"

#include <algorithm>
#include <limits>
#include <utility>

#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NApplication::NRuntime {

namespace {

bool IsTerminal(EMainCommandState state) {
    return state == EMainCommandState::COMPLETED || state == EMainCommandState::FAILED ||
           state == EMainCommandState::SKIPPED;
}

} // namespace

MainCompletion::MainCompletion(std::shared_ptr<State> state)
    : m_state(std::move(state)) {
}

EMainCommandState MainCompletion::GetState() const {
    std::lock_guard lock{m_state->Mutex};
    return m_state->Value;
}

std::exception_ptr MainCompletion::GetFailure() const {
    std::lock_guard lock{m_state->Mutex};
    return m_state->Failure;
}

EMainCommandState MainCompletion::Wait() const {
    std::unique_lock lock{m_state->Mutex};
    if (!IsTerminal(m_state->Value) && std::this_thread::get_id() == m_state->Consumer) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Main consumer cannot wait for queued main work");
    }
    m_state->Changed.wait(lock, [this] { return IsTerminal(m_state->Value); });
    return m_state->Value;
}

MainExecutor::MainExecutor()
    : m_consumer(std::this_thread::get_id()) {
}

MainExecutor::~MainExecutor() {
    Stop();
}

void MainExecutor::ValidateConsumer() const {
    if (std::this_thread::get_id() != m_consumer) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Main executor requires its creating thread");
    }
}

MainExecutor::Generation MainExecutor::Start(Wakeup wakeup) {
    ValidateConsumer();
    std::lock_guard lock{m_mutex};
    if (m_running || m_draining || m_stopping != 0 || m_generation == std::numeric_limits<Generation>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Main executor cannot start in its current state");
    }
    m_wakeup = wakeup;
    ++m_generation;
    m_running = true;
    m_frameBurst = 0;
    m_diagnostics = {};
    return m_generation;
}

void MainExecutor::Finish(Entry& entry, EMainCommandState state, std::exception_ptr failure) {
    // Release arbitrary captures outside both locks, before publishing terminal completion.
    entry.Function = {};
    {
        std::lock_guard lock{entry.Completion->Mutex};
        entry.Completion->Failure = std::move(failure);
        entry.Completion->Value = state;
    }
    entry.Completion->Changed.notify_all();
}

void MainExecutor::Stop() noexcept {
    std::list<Entry> skipped;
    Wakeup wakeup;
    {
        std::lock_guard lock{m_mutex};
        ++m_stopping;
        m_running = false;
        skipped.swap(m_queue);
        std::swap(wakeup, m_wakeup);
    }
    for (Entry& entry: skipped) {
        Finish(entry, EMainCommandState::SKIPPED);
    }
    wakeup = {};
    {
        std::lock_guard lock{m_mutex};
        --m_stopping;
    }
}

MainExecutor::Generation MainExecutor::GetGeneration() const {
    std::lock_guard lock{m_mutex};
    return m_generation;
}

void MainExecutor::Invoke(Command command, std::unique_lock<std::mutex>* admissionLock) {
    if (!command) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Main command is empty");
    }
    Generation generation = 0;
    {
        std::lock_guard lock{m_mutex};
        if (m_generation == 0) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Main executor has never started");
        }
        if (!m_running) {
            return;
        }
        generation = m_generation;
    }
    if (std::this_thread::get_id() == m_consumer) {
        if (admissionLock != nullptr) {
            admissionLock->unlock();
        }
        command();
        return;
    }
    const auto waitStarted = std::chrono::steady_clock::now();
    const MainCompletion completion = Post(generation, std::move(command));
    if (admissionLock != nullptr) {
        admissionLock->unlock();
    }
    const auto state = completion.Wait();
    {
        std::lock_guard lock{m_mutex};
        if (generation == m_generation) {
            m_diagnostics.BlockedTime += std::chrono::steady_clock::now() - waitStarted;
        }
    }
    if (state == EMainCommandState::FAILED) {
        std::rethrow_exception(completion.GetFailure());
    }
}

MainCompletion MainExecutor::Post(Generation generation, Command command) {
    if (!command) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Main command is empty");
    }
    Entry entry{NCommon::FrameOriginScope::Current(),
                std::chrono::steady_clock::now(),
                std::move(command),
                std::make_shared<MainCompletion::State>()};
    entry.Completion->Consumer = m_consumer;
    MainCompletion completion{entry.Completion};
    {
        std::lock_guard lock{m_mutex};
        if (m_generation == 0) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Main executor has never started");
        }
        if (m_running && generation == m_generation) {
            m_queue.push_back(std::move(entry));
            m_diagnostics.PeakDepth = std::max(m_diagnostics.PeakDepth, m_queue.size());
            // Serialize the native signal with Stop, so it cannot access Window after Stop returns.
            // Only a nonthrowing, non-reentrant platform notifier is allowed here, not a command callback.
            if (m_wakeup) {
                m_wakeup();
            }
            return completion;
        }
    }
    Finish(entry, EMainCommandState::SKIPPED);
    return completion;
}

std::size_t MainExecutor::Drain(std::size_t limit) {
    ValidateConsumer();
    {
        std::lock_guard lock{m_mutex};
        if (m_draining) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Main command dispatch is not reentrant");
        }
        m_draining = true;
    }
    // Everything after this point is nonthrowing except platform mutex failures.
    std::size_t count = 0;
    for (; count < limit; ++count) {
        Entry entry;
        {
            std::lock_guard lock{m_mutex};
            if (!m_running || m_queue.empty()) {
                break;
            }
            auto selected = m_queue.end();
            auto unframed = m_queue.end();
            for (auto it = m_queue.begin(); it != m_queue.end(); ++it) {
                if (!it->Origin) {
                    if (unframed == m_queue.end()) {
                        unframed = it;
                    }
                } else if (selected == m_queue.end() || it->Origin->RunGeneration < selected->Origin->RunGeneration ||
                           (it->Origin->RunGeneration == selected->Origin->RunGeneration &&
                            it->Origin->FrameSequence < selected->Origin->FrameSequence)) {
                    selected = it;
                }
            }
            if (selected == m_queue.end() || (unframed != m_queue.end() && m_frameBurst >= FRAME_BURST)) {
                selected = unframed;
            }
            m_frameBurst = selected->Origin ? std::min(FRAME_BURST, m_frameBurst + 1) : 0;
            entry = std::move(*selected);
            m_queue.erase(selected);
            ++m_diagnostics.Dispatched;
            m_diagnostics.LastOrigin = entry.Origin;
            m_diagnostics.MaxQueueAge = std::max(m_diagnostics.MaxQueueAge,
                                                 std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::steady_clock::now() - entry.Enqueued));
            std::lock_guard stateLock{entry.Completion->Mutex};
            entry.Completion->Value = EMainCommandState::RUNNING;
        }
        std::exception_ptr failure;
        try {
            const NCommon::FrameOriginScope origin{entry.Origin};
            entry.Function();
        } catch (...) {
            failure = std::current_exception();
        }
        Finish(entry, failure ? EMainCommandState::FAILED : EMainCommandState::COMPLETED, failure);
    }
    {
        std::lock_guard lock{m_mutex};
        m_draining = false;
    }
    return count;
}

std::size_t MainExecutor::GetPendingCount() const {
    std::lock_guard lock{m_mutex};
    return m_queue.size();
}

MainExecutor::Diagnostics MainExecutor::GetDiagnostics() const {
    std::lock_guard lock{m_mutex};
    return m_diagnostics;
}

} // namespace NApplication::NRuntime

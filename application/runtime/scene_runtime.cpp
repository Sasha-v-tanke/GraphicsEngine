#include "scene_runtime.h"

#include <chrono>
#include <utility>

#include <engine/runtime/world_update.h>
#include <lib/common/error/exception.h>
#include <renderer/extraction.h>

namespace NApplication::NRuntime {

struct SceneRuntime::Binding {
    ScenePublication Publication;
    std::chrono::steady_clock::time_point AdmittedAt;
    std::shared_ptr<NScene::Scene> Source;
    std::optional<ViewRegistry::CapturedView> View;
    const NRenderer::RenderWorld* Snapshot = nullptr;
    NCommon::TaskSystem* Tasks = nullptr;
};

SceneRuntime::SceneRuntime(NResources::ResourceManager& resources,
                           Consumer consumer,
                           std::function<void()> drain,
                           CaptureView captureView,
                           ViewConsumer viewConsumer)
    : m_resources(resources)
    , m_consumer(std::move(consumer))
    , m_captureView(std::move(captureView))
    , m_viewConsumer(std::move(viewConsumer))
    , m_drain(std::move(drain)) {
    if (!m_consumer) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Scene consumer is empty");
    }
}

std::optional<NEngine::FrameKey> SceneRuntime::TryBeginFrame(NEngine::Engine& engine,
                                                             NScene::SceneManager& scenes,
                                                             const std::function<void(NScene::SceneManager&)>& publish,
                                                             const ReserveFrame& reserve) {
    if (std::this_thread::get_id() != m_owner || (m_engine != nullptr && m_engine != &engine)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene publication requires its owner Engine/thread");
    }
    const auto frame = reserve ? reserve(engine) : engine.TryBeginFrame();
    if (!frame) {
        return {};
    }
    try {
        scenes.BeginPublication();
        if (publish) {
            publish(scenes);
        }
        scenes.EndPublication();
        auto binding = std::make_shared<Binding>();
        binding->Publication.Frame = *frame;
        binding->AdmittedAt = std::chrono::steady_clock::now();
        binding->Publication.Scene = scenes.GetActiveHandle();
        binding->Source = scenes.AcquireActive();
        if (m_captureView) {
            binding->View = m_captureView(scenes);
        }
        if (binding->Source) {
            binding->Publication.Name = binding->Source->GetName();
        }
        // Replacement only follows Engine admission into this physical slot: all its old GPU users retired.
        // Destroy the previous binding outside the metadata lock, including exceptional paths.
        std::shared_ptr<Binding> retired;
        {
            std::lock_guard lock{m_mutex};
            if (m_slots.size() <= frame->GetSlotIndex()) {
                m_slots.resize(frame->GetSlotIndex() + 1);
            }
            retired = std::exchange(m_slots[frame->GetSlotIndex()], std::move(binding));
            m_engine = &engine;
        }
    } catch (...) {
        scenes.EndPublication();
        (void)engine.AbortFrame(*frame);
        throw;
    }
    return frame;
}

bool SceneRuntime::AbortFrame(NEngine::Engine& engine, NEngine::FrameKey frame) {
    if (std::this_thread::get_id() != m_owner || m_engine != &engine) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene abort requires its owner Engine/thread");
    }
    if (!engine.AbortFrame(frame)) {
        return false;
    }
    // Engine rejected all live/submitted reservations above. Retire the Scene outside the metadata lock.
    std::shared_ptr<Binding> retired;
    {
        std::lock_guard lock{m_mutex};
        if (frame.GetSlotIndex() < m_slots.size()) {
            auto& binding = m_slots[frame.GetSlotIndex()];
            if (binding && binding->Publication.Frame == frame) {
                retired = std::exchange(binding, {});
            }
        }
    }
    return true;
}

std::shared_ptr<SceneRuntime::Binding> SceneRuntime::GetBinding(const NEngine::NRuntime::FrameContext& frame) {
    std::lock_guard lock{m_mutex};
    const auto handle = frame.GetFrame();
    if (handle.GetSlotIndex() < m_slots.size()) {
        const auto& binding = m_slots[handle.GetSlotIndex()];
        if (binding && binding->Publication.Frame.GetFrameSequence() == handle.GetFrameIndex() &&
            binding->Publication.Frame.GetGeneration() == handle.GetGeneration()) {
            return binding;
        }
    }
    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Frame has no matching scene publication");
}

void SceneRuntime::Update(const NEngine::NRuntime::FrameContext&) {
    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene Update requires scheduled completion");
}

void SceneRuntime::ScheduleUpdate(const NEngine::NRuntime::FrameContext& frame,
                                  NCommon::TaskSystem& tasks,
                                  std::shared_ptr<NEngine::NRuntime::UpdateCompletion> completion) {
    if (completion->IsStopRequested()) {
        completion->Finish({.Status = NEngine::NRuntime::EUpdateStatus::CANCELLED});
        return;
    }
    const auto binding = GetBinding(frame);
    binding->Tasks = &tasks;
    double deltaTime = 0.0;
    {
        std::lock_guard lock{m_mutex};
        if (binding->Source && m_previousUpdate && m_previousScene == binding->Publication.Scene &&
            binding->AdmittedAt >= *m_previousUpdate) {
            deltaTime = std::chrono::duration<double>(binding->AdmittedAt - *m_previousUpdate).count();
        }
        m_previousUpdate = binding->Source ? std::optional{binding->AdmittedAt} : std::nullopt;
        m_previousScene = binding->Publication.Scene;
    }
    if (!binding->Source) {
        completion->Finish();
        return;
    }
    auto world = std::shared_ptr<NEcs::World>{binding->Source, &binding->Source->GetWorld()};
    NEngine::NRuntime::ScheduleWorldUpdate(std::move(world), tasks, completion, deltaTime);
}

void SceneRuntime::FinalizePostUpdate(const NEngine::NRuntime::FrameContext& frame) {
    const auto binding = GetBinding(frame);
    if (binding->Source) {
        binding->Source->GetWorld().ApplyDeferredStructuralChanges();
    }
}

NCommon::TaskHandle SceneRuntime::ScheduleExtract(const NEngine::NRuntime::FrameContext& frame,
                                                  NCommon::TaskContext& task) {
    const auto binding = GetBinding(frame);
    const auto source = binding->Source;
    auto& world = source ? source->GetWorld() : m_empty;

    if (!source) {
        m_renderScenes.Sweep();
        return NRenderer::NInternal::ScheduleRenderWorldExtraction(
                world,
                m_resources,
                frame.GetStorage(),
                task,
                [binding](const NRenderer::RenderWorld& snapshot) { binding->Snapshot = &snapshot; });
    }

    return m_renderScenes.Schedule(world,
                                   std::weak_ptr<const void>{source},
                                   m_resources,
                                   frame.GetStorage(),
                                   *binding->Tasks,
                                   task,
                                   [binding, source](const NRenderer::RenderWorld& snapshot) {
                                       binding->Snapshot = &snapshot;
                                       // The closure pins the existing Scene owner through extraction publication.
                                       binding->Source.reset();
                                   });
}

void SceneRuntime::Draw(const NEngine::NRuntime::FrameContext& frame) {
    if (frame.IsStopRequested()) {
        return;
    }
    const auto binding = GetBinding(frame);
    if (binding->Snapshot == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene snapshot was not extracted");
    }
    const auto& plan = NRenderer::Renderer::Prepare(*binding->Snapshot, frame.GetMemoryResource());
    if (binding->View && m_viewConsumer) {
        const ViewSnapshot view = ViewRegistry::PublishCaptured(*binding->View, *binding->Snapshot);
        m_viewConsumer(frame, binding->Publication, *binding->Snapshot, plan, view);
    } else {
        m_consumer(frame, binding->Publication, *binding->Snapshot, plan);
    }
}

void SceneRuntime::Drain() noexcept {
    if (m_drain) {
        m_drain();
    }
    std::vector<std::shared_ptr<Binding>> retired;
    {
        std::lock_guard lock{m_mutex};
        retired.swap(m_slots);
        m_previousUpdate.reset();
        m_previousScene.reset();
    }
    retired.clear();
    m_renderScenes.Reset();
}

} // namespace NApplication::NRuntime

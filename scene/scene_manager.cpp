#include "scene_manager.h"

#include <atomic>
#include <limits>
#include <utility>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>

namespace NScene {

SceneManager::SceneManager()
    : m_ownerId(AcquireOwnerId())
    , m_thread(std::this_thread::get_id()) {
}

std::uint64_t SceneManager::AcquireOwnerId() {
    static std::atomic<std::uint64_t> next{1};
    auto current = next.load(std::memory_order_relaxed);
    while (true) {
        if (current == std::numeric_limits<std::uint64_t>::max()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "SceneManager identity space is exhausted");
        }
        if (next.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
            return current;
        }
    }
}

void SceneManager::ValidateThread() const {
    if (std::this_thread::get_id() != m_thread) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "SceneManager requires its owner thread");
    }
}

void SceneManager::ValidatePublication() const {
    ValidateThread();
    if (m_runtimeControlled && !m_publicationOpen) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene changes during Run require a frame request");
    }
}

void SceneManager::SetRuntimeControlled(bool controlled) {
    ValidateThread();
    m_runtimeControlled = controlled;
    if (!controlled) {
        m_publicationOpen = false;
    }
}

void SceneManager::BeginPublication() {
    ValidateThread();
    if (m_publicationOpen) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Nested scene publication");
    }
    m_publicationOpen = true;
}

void SceneManager::EndPublication() noexcept {
    m_publicationOpen = false;
}

bool SceneManager::Contains(SceneHandle handle) const noexcept {
    return handle.m_ownerId == m_ownerId && handle.m_slotIndex < m_entries.size() &&
           m_entries[handle.m_slotIndex].Generation == handle.m_generation &&
           m_entries[handle.m_slotIndex].Value != nullptr;
}

void SceneManager::ValidateHandle(SceneHandle handle) const {
    if (!Contains(handle)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_FOUND, "Scene handle is stale, foreign or unregistered");
    }
}

SceneHandle SceneManager::CreateScene(std::string name, SceneId id) {
    ValidateThread();
    return RegisterScene(std::make_unique<Scene>(std::move(name), id));
}

SceneHandle SceneManager::RegisterScene(std::unique_ptr<Scene> scene) {
    return RegisterSceneImpl(std::move(scene), nullptr);
}

SceneHandle SceneManager::RegisterSceneImpl(std::unique_ptr<Scene> scene, void (*beforeKnownInsert)()) {
    ValidateThread();
    if (scene == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Cannot register a null scene");
    }
    const SceneId persistentId = scene->GetSceneId();
    if (persistentId.IsValid() && m_persistentScenes.contains(persistentId)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Persistent scene identity collision");
    }
    std::shared_ptr<Scene> value{std::move(scene)};
    value->AdoptIdentityThread(m_thread);
    const bool reuse = !m_freeSlots.empty();
    const std::size_t index = reuse ? m_freeSlots.back() : m_entries.size();
    const std::uint64_t generation = reuse ? m_entries[index].Generation : 1;
    const SceneHandle handle{m_ownerId, index, generation};
    if (!reuse) {
        m_entries.reserve(m_entries.size() + 1);
    }
    if (persistentId.IsValid()) {
        const auto inserted = m_persistentScenes.emplace(persistentId, handle);
        try {
            if (beforeKnownInsert != nullptr) {
                beforeKnownInsert();
            }
            m_knownScenes.insert(persistentId);
        } catch (...) {
            m_persistentScenes.erase(inserted.first);
            throw;
        }
    }
    // Capacity and both registries are ready; publishing the slot cannot allocate.
    if (reuse) {
        m_entries[index].Value = std::move(value);
        m_freeSlots.pop_back();
    } else {
        m_entries.push_back({std::move(value), generation});
    }
    return handle;
}

bool SceneManager::IsRegistered(SceneHandle handle) const {
    ValidateThread();
    return Contains(handle);
}

std::shared_ptr<Scene> SceneManager::Acquire(SceneHandle handle) const {
    ValidateThread();
    ValidateHandle(handle);
    return m_entries[handle.m_slotIndex].Value;
}

void SceneManager::Activate(SceneHandle handle) {
    ValidatePublication();
    ValidateHandle(handle);
    m_active = handle;
}

void SceneManager::Deactivate() {
    ValidatePublication();
    m_active.reset();
}

void SceneManager::Unload(SceneHandle handle) {
    ValidatePublication();
    ValidateHandle(handle);
    auto& entry = m_entries[handle.m_slotIndex];
    const SceneId persistentId = entry.Value->GetSceneId();
    if (entry.Generation != std::numeric_limits<std::uint64_t>::max()) {
        // Reserve reuse before invalidating anything: allocation failure leaves the registry unchanged.
        m_freeSlots.push_back(handle.m_slotIndex);
        ++entry.Generation;
    }
    if (m_active == handle) {
        m_active.reset();
    }
    if (persistentId.IsValid()) {
        m_persistentScenes.erase(persistentId);
    }
    // Release last ownership only after registry mutation is complete.
    auto retired = std::move(entry.Value);
}

std::optional<SceneHandle> SceneManager::GetActiveHandle() const {
    ValidateThread();
    return m_active;
}

std::shared_ptr<Scene> SceneManager::AcquireActive() const {
    ValidateThread();
    return m_active.has_value() ? Acquire(*m_active) : nullptr;
}

ObjectResolution SceneManager::ResolveObject(SceneObjectId id) const {
    ValidateThread();
    if (!id.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Persistent scene object identity is invalid");
    }
    const auto entry = m_persistentScenes.find(id.Scene);
    if (entry == m_persistentScenes.end()) {
        return {m_knownScenes.contains(id.Scene) ? EObjectResolveStatus::UNLOADED : EObjectResolveStatus::MISSING, {}};
    }
    if (!m_active || *m_active != entry->second) {
        return {EObjectResolveStatus::UNLOADED, {}};
    }
    return Acquire(entry->second)->ResolveObject(id.Object);
}

} // namespace NScene

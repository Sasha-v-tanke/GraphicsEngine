#include "scene.h"

#include <set>
#include <utility>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>

namespace NScene {

void Scene::ValidateIdentityPhase() const {
    if (m_ownerThread != std::this_thread::get_id()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene identity access requires its owner thread");
    }
    if (m_world.IsRunningSystems_.load() || m_world.m_isCommitting.load() || m_world.ExecutionPoisoned_.load()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scene identity access requires a quiescent World");
    }
}

void Scene::AdoptIdentityThread(std::thread::id thread) noexcept {
    m_ownerThread = thread;
}

void Scene::ReserveObjectIds(std::span<const PersistentObjectId> ids) {
    ValidateIdentityPhase();
    std::set<PersistentObjectId> incoming;
    for (PersistentObjectId id: ids) {
        if (!id.IsValid()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Persistent object identity is invalid");
        }
        if (!incoming.insert(id).second || m_objects.contains(id)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Persistent object identity collision");
        }
    }
    auto staged = m_objects;
    for (PersistentObjectId id: incoming) {
        staged.emplace(id, std::nullopt);
    }
    m_objects.swap(staged);
}

void Scene::ReserveRemappedObjectIds(std::span<const std::pair<PersistentObjectId, PersistentObjectId>> remap) {
    ValidateIdentityPhase();
    std::set<PersistentObjectId> localIds;
    std::set<PersistentObjectId> destinationIds;
    for (const auto& [source, destination]: remap) {
        if (!source.IsValid() || !destination.IsValid()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Prefab object remap contains an invalid ID");
        }
        if (!localIds.insert(source).second || !destinationIds.insert(destination).second ||
            m_objects.contains(destination)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Prefab object remap collides");
        }
    }
    auto staged = m_objects;
    for (PersistentObjectId id: destinationIds) {
        staged.emplace(id, std::nullopt);
    }
    m_objects.swap(staged);
}

void Scene::BindObject(PersistentObjectId id, NEcs::EntityReference entity) {
    ValidateIdentityPhase();
    if (!id.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Persistent object identity is invalid");
    }
    const NEcs::World::EStructuralState state = m_world.GetStructuralState(entity);
    if (state != NEcs::World::EStructuralState::ALIVE && state != NEcs::World::EStructuralState::PENDING_CREATE) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Cannot bind an absent or retiring entity");
    }
    const auto existing = m_objects.find(id);
    if (existing != m_objects.end() && existing->second.has_value()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Persistent object identity collision");
    }
    for (const auto& [otherId, reference]: m_objects) {
        if (reference == entity && otherId != id) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Entity already has a persistent identity");
        }
    }
    m_objects[id] = entity;
}

void Scene::ForgetDestroyedObject(PersistentObjectId id) {
    ValidateIdentityPhase();
    const auto entry = m_objects.find(id);
    if (entry == m_objects.end()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_FOUND, "Persistent object identity is not reserved");
    }
    if (entry->second && m_world.GetStructuralState(*entry->second) != NEcs::World::EStructuralState::DESTROYED) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Cannot release an object that is still in World");
    }
    // Keep the destroyed reference as a local tombstone; it must never be rebound.
    if (!entry->second) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Cannot forget an unbound reservation");
    }
}

ObjectResolution Scene::ResolveObject(PersistentObjectId id) const {
    ValidateIdentityPhase();
    if (!id.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Persistent object identity is invalid");
    }
    const auto entry = m_objects.find(id);
    if (entry == m_objects.end()) {
        return {EObjectResolveStatus::MISSING, {}};
    }
    if (!entry->second) {
        return {EObjectResolveStatus::PENDING, {}};
    }
    switch (m_world.GetStructuralState(*entry->second)) {
    case NEcs::World::EStructuralState::PENDING_CREATE:
    case NEcs::World::EStructuralState::PENDING_DESTROY:
        return {EObjectResolveStatus::PENDING, {}};
    case NEcs::World::EStructuralState::ALIVE:
        return {EObjectResolveStatus::LOADED, entry->second};
    case NEcs::World::EStructuralState::DESTROYED:
        return {EObjectResolveStatus::MISSING, {}};
    }
    return {EObjectResolveStatus::MISSING, {}};
}

std::optional<PersistentObjectId> Scene::FindObjectId(NEcs::EntityReference entity) const {
    ValidateIdentityPhase();
    if (m_world.GetStructuralState(entity) != NEcs::World::EStructuralState::ALIVE) {
        return std::nullopt;
    }
    for (const auto& [id, reference]: m_objects) {
        if (reference == entity) {
            return id;
        }
    }
    return std::nullopt;
}

NEcs::EntityRef Scene::CreatePersistentEntity(PersistentObjectId id, std::string name) {
    ValidateIdentityPhase();
    if (!id.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Persistent object identity is invalid");
    }
    if (m_objects.contains(id)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Persistent object identity collision");
    }
    NEcs::EntityRef entity = CreateEntity(std::move(name));
    BindObject(id, entity.GetReference());
    return entity;
}

} // namespace NScene

#pragma once

#include "scene_identity.h"

#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/ecs/name_component.h>
#include <GraphicsEngine/ecs/system_context.h>
#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NScene {

class Scene: private NCommon::NonTransferable {
public:
    explicit Scene(std::string name = {}, SceneId id = {})
        : m_name(std::move(name))
        , m_sceneId(id)
        , m_ownerThread(std::this_thread::get_id()) {
    }

    virtual ~Scene() = default;

    [[nodiscard]] const std::string& GetName() const noexcept {
        return m_name;
    }

    [[nodiscard]] SceneId GetSceneId() const noexcept {
        return m_sceneId;
    }

    // Only authoring/persisted objects receive IDs. These methods require the scene owner and a quiescent World.
    // Callers must exclude new World work for the entire operation (runtime frame admission does this).
    // The phase preflight is not a lock or an admission guard.
    void ReserveObjectIds(std::span<const PersistentObjectId> ids);
    // Prefab local IDs may repeat across instances; destination IDs must be unique scene-wide.
    void ReserveRemappedObjectIds(std::span<const std::pair<PersistentObjectId, PersistentObjectId>> remap);
    void BindObject(PersistentObjectId id, NEcs::EntityReference entity);
    // Retains the destroyed identity as a tombstone for this Scene lifetime.
    void ForgetDestroyedObject(PersistentObjectId id);
    [[nodiscard]] ObjectResolution ResolveObject(PersistentObjectId id) const;
    [[nodiscard]] std::optional<PersistentObjectId> FindObjectId(NEcs::EntityReference entity) const;
    [[nodiscard]] NEcs::EntityRef CreatePersistentEntity(PersistentObjectId id, std::string name = {});

    [[nodiscard]] NEcs::World& GetWorld() noexcept {
        return m_world;
    }

    [[nodiscard]] const NEcs::World& GetWorld() const noexcept {
        return m_world;
    }

    [[nodiscard]] NEcs::EntityRef CreateEntity(std::string name = {}) {
        const NEcs::EntityReference identity =
                name.empty() ? m_world.QueueCreateEntity()
                             : m_world.QueueCreateEntityWithComponent(NEcs::NameComponent{std::move(name)});
        return m_world.GetEntityRef(identity);
    }

    template<typename TSystem, typename... TArgs>
    void AddSystem(TArgs&&... args) {
        using Access = typename TSystem::Access;
        auto schedule = NEcs::NSystem::MakeSchedule<TSystem>();
        const auto structuralOrder = static_cast<std::uint32_t>(schedule.Id);
        auto system = std::make_shared<TSystem>(std::forward<TArgs>(args)...);
        m_world.RegisterTypedSystem(
                static_cast<Access*>(nullptr),
                [system = std::move(system)](NEcs::World& world) {
                    NEcs::NSystem::SystemContext<Access> context{world};
                    system->Update(context);
                },
                std::move(schedule),
                structuralOrder);
    }

    // Offline/initialization convenience. Runtime also commits at the existing safe World boundaries.
    void CommitPending() {
        m_world.CommitPending();
    }

private:
    void ValidateIdentityPhase() const;
    void AdoptIdentityThread(std::thread::id thread) noexcept;

private:
    std::string m_name;
    const SceneId m_sceneId;
    std::thread::id m_ownerThread;
    std::map<PersistentObjectId, std::optional<NEcs::EntityReference>> m_objects;
    NEcs::World m_world;
    friend class SceneManager;
};

} // namespace NScene

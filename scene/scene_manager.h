#pragma once

#include "scene.h"
#include "scene_handle.h"

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace NApplication {
class Application;
namespace NRuntime {
class SceneRuntime;
}
} // namespace NApplication

namespace NScene {

// Registry/publication operations belong to the creating thread. Acquired scenes may be retained by World jobs.
class SceneManager final: private NCommon::NonTransferable {
public:
    SceneManager();

    [[nodiscard]] SceneHandle CreateScene(std::string name = {}, SceneId id = {});
    [[nodiscard]] SceneHandle RegisterScene(std::unique_ptr<Scene> scene);
    [[nodiscard]] bool IsRegistered(SceneHandle handle) const;
    [[nodiscard]] std::shared_ptr<Scene> Acquire(SceneHandle handle) const;

    void Activate(SceneHandle handle);
    void Deactivate();
    void Unload(SceneHandle handle);

    [[nodiscard]] std::optional<SceneHandle> GetActiveHandle() const;
    [[nodiscard]] std::shared_ptr<Scene> AcquireActive() const;
    [[nodiscard]] ObjectResolution ResolveObject(SceneObjectId id) const;

private:
    struct Entry {
        std::shared_ptr<Scene> Value;
        std::uint64_t Generation = 1;
    };

    static std::uint64_t AcquireOwnerId();
    SceneHandle RegisterSceneImpl(std::unique_ptr<Scene> scene, void (*beforeKnownInsert)());
    void ValidateThread() const;
    void ValidatePublication() const;
    void SetRuntimeControlled(bool controlled);
    void BeginPublication();
    void EndPublication() noexcept;
    void ValidateHandle(SceneHandle handle) const;
    [[nodiscard]] bool Contains(SceneHandle handle) const noexcept;

    std::uint64_t m_ownerId;
    std::thread::id m_thread;
    std::vector<Entry> m_entries;
    std::vector<std::size_t> m_freeSlots;
    std::map<SceneId, SceneHandle> m_persistentScenes;
    std::set<SceneId> m_knownScenes;
    std::optional<SceneHandle> m_active;
    bool m_runtimeControlled = false;
    bool m_publicationOpen = false;
    friend struct SceneManagerRegistrationTestAccess;
    friend class NApplication::Application;
    friend class NApplication::NRuntime::SceneRuntime;
};

} // namespace NScene

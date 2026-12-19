#include <GraphicsEngine/scene/scene_manager.h>

int main() {
    NScene::SceneManager manager;
    const NScene::SceneId sceneId{31, 40};
    const NScene::PersistentObjectId objectId{25, 70};
    const NScene::SceneHandle handle = manager.CreateScene("installed", sceneId);
    manager.Activate(handle);
    const auto scene = manager.Acquire(handle);
    static_cast<void>(scene->CreatePersistentEntity(objectId));
    if (manager.ResolveObject({sceneId, objectId}).Status != NScene::EObjectResolveStatus::PENDING) {
        return 1;
    }
    scene->CommitPending();
    const NScene::ObjectResolution resolved = manager.ResolveObject({sceneId, objectId});
    return resolved.Status == NScene::EObjectResolveStatus::LOADED && resolved.Entity ? 0 : 2;
}

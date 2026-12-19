#include <future>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include <GraphicsEngine/lib/thread/task/task_system.h>
#include <GraphicsEngine/scene/scene_manager.h>
#include <ecs/internal/system_run.h>
#include <gtest/gtest.h>
#include <tests/common/test_error.h>

namespace NScene {

struct SceneManagerRegistrationTestAccess {
    static void FailRegistration(SceneManager& manager, SceneId id) {
        static_cast<void>(
                manager.RegisterSceneImpl(std::make_unique<Scene>("failure", id), [] { throw std::bad_alloc{}; }));
    }
};

} // namespace NScene

namespace {

constexpr NScene::SceneId FIRST_SCENE{1, 5};
constexpr NScene::SceneId SECOND_SCENE{2, 5};
constexpr NScene::PersistentObjectId LOCAL_ID{0, 7};
constexpr NScene::PersistentObjectId NEXT_ID{0, 8};

TEST(SceneIdentity, SameLocalIdIsDistinctAcrossScenesAndInactiveReferencesRemainUnloaded) {
    NScene::SceneManager manager;
    const NScene::SceneHandle first = manager.CreateScene("one", FIRST_SCENE);
    const NScene::SceneHandle second = manager.CreateScene("two", SECOND_SCENE);
    const auto left = manager.Acquire(first)->CreatePersistentEntity(LOCAL_ID);
    const auto right = manager.Acquire(second)->CreatePersistentEntity(LOCAL_ID);
    manager.Acquire(first)->CommitPending();
    manager.Acquire(second)->CommitPending();
    manager.Activate(first);
    const auto loaded = manager.ResolveObject({FIRST_SCENE, LOCAL_ID});
    ASSERT_TRUE(loaded.Entity.has_value());
    EXPECT_EQ(loaded.Status, NScene::EObjectResolveStatus::LOADED);
    EXPECT_EQ(*loaded.Entity, left.GetReference());
    EXPECT_EQ(manager.ResolveObject({SECOND_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::UNLOADED);
    manager.Activate(second);
    EXPECT_EQ(*manager.ResolveObject({SECOND_SCENE, LOCAL_ID}).Entity, right.GetReference());
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::UNLOADED);
    manager.Deactivate();
    EXPECT_EQ(manager.ResolveObject({SECOND_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::UNLOADED);
}

TEST(SceneIdentity, PendingCreationAndDestroyNeverExposeRuntimeReference) {
    NScene::SceneManager manager;
    const NScene::SceneHandle handle = manager.CreateScene("pending", FIRST_SCENE);
    manager.Activate(handle);
    auto scene = manager.Acquire(handle);
    scene->ReserveObjectIds(std::vector{NEXT_ID});
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, NEXT_ID}).Status, NScene::EObjectResolveStatus::PENDING);
    NEcs::EntityRef pending = scene->CreatePersistentEntity(LOCAL_ID);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::PENDING);
    EXPECT_FALSE(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Entity.has_value());
    scene->CommitPending();
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::LOADED);
    EXPECT_EQ(scene->FindObjectId(pending.GetReference()), LOCAL_ID);
    pending.Destroy();
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::PENDING);
    scene->CommitPending();
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
    EXPECT_FALSE(scene->FindObjectId(pending.GetReference()).has_value());
    const NEcs::EntityRef replacement = scene->CreateEntity();
    scene->CommitPending();
    EXPECT_NE(replacement.GetReference(), pending.GetReference());
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
    scene->ForgetDestroyedObject(LOCAL_ID);
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS,
                       [&] { scene->BindObject(LOCAL_ID, replacement.GetReference()); });
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS,
                       [&] { static_cast<void>(scene->CreatePersistentEntity(LOCAL_ID)); });
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS, [&] { scene->ReserveObjectIds(std::vector{LOCAL_ID}); });
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS, [&] {
        scene->ReserveRemappedObjectIds(
                std::vector<std::pair<NScene::PersistentObjectId, NScene::PersistentObjectId>>{{NEXT_ID, LOCAL_ID}});
    });
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
    EXPECT_FALSE(scene->FindObjectId(replacement.GetReference()).has_value());
}

TEST(SceneIdentity, ImportCollisionIsRejectedBeforeMaterialization) {
    NScene::Scene scene("authoring", FIRST_SCENE);
    scene.ReserveObjectIds(std::vector{LOCAL_ID});
    const std::size_t before = scene.GetWorld().GetAliveEntityCount();
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS,
                       [&] { static_cast<void>(scene.CreatePersistentEntity(LOCAL_ID)); });
    EXPECT_EQ(scene.GetWorld().GetAliveEntityCount(), before);
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS,
                       [&] { scene.ReserveObjectIds(std::vector{NEXT_ID, LOCAL_ID}); });
    EXPECT_EQ(scene.ResolveObject(NEXT_ID).Status, NScene::EObjectResolveStatus::MISSING);
    const NEcs::EntityRef existing = scene.CreateEntity();
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS,
                       [&] { scene.ReserveObjectIds(std::vector{LOCAL_ID, LOCAL_ID}); });
    scene.BindObject(LOCAL_ID, existing.GetReference());
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS, [&] { scene.BindObject(NEXT_ID, existing.GetReference()); });
    scene.CommitPending();
    EXPECT_EQ(scene.ResolveObject(LOCAL_ID).Status, NScene::EObjectResolveStatus::LOADED);
}

TEST(SceneIdentity, PrefabRemapSeparatesInstancesAndRejectsAtomicCollision) {
    NScene::Scene scene("prefabs", FIRST_SCENE);
    const NScene::PersistentObjectId first{11, 1};
    const NScene::PersistentObjectId second{11, 2};
    const NScene::PersistentObjectId third{12, 1};
    const std::vector<std::pair<NScene::PersistentObjectId, NScene::PersistentObjectId>> instanceOne{{LOCAL_ID, first},
                                                                                                     {NEXT_ID, second}};
    const std::vector<std::pair<NScene::PersistentObjectId, NScene::PersistentObjectId>> instanceTwo{{LOCAL_ID, third}};
    scene.ReserveRemappedObjectIds(instanceOne);
    scene.ReserveRemappedObjectIds(instanceTwo);
    EXPECT_EQ(scene.ResolveObject(first).Status, NScene::EObjectResolveStatus::PENDING);
    EXPECT_EQ(scene.ResolveObject(third).Status, NScene::EObjectResolveStatus::PENDING);
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS, [&] {
        scene.ReserveRemappedObjectIds(std::vector<std::pair<NScene::PersistentObjectId, NScene::PersistentObjectId>>{
                {LOCAL_ID, NScene::PersistentObjectId{14, 1}},
                {NEXT_ID, third}});
    });
    EXPECT_EQ(scene.ResolveObject({14, 1}).Status, NScene::EObjectResolveStatus::MISSING);
    const NEcs::EntityRef entity = scene.CreateEntity();
    scene.BindObject(third, entity.GetReference());
    scene.CommitPending();
    EXPECT_EQ(scene.FindObjectId(entity.GetReference()), third);
}

TEST(SceneIdentity, UnloadAndGenerationReuseDoNotReviveOldSceneIdentity) {
    NScene::SceneManager manager;
    const NScene::SceneHandle handle = manager.CreateScene("old", FIRST_SCENE);
    manager.Activate(handle);
    static_cast<void>(manager.Acquire(handle)->CreatePersistentEntity(LOCAL_ID));
    manager.Acquire(handle)->CommitPending();
    auto retained = manager.Acquire(handle);
    manager.Unload(handle);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::UNLOADED);
    const NScene::SceneHandle reused = manager.CreateScene("new", SECOND_SCENE);
    EXPECT_EQ(reused.GetSlotIndex(), handle.GetSlotIndex());
    EXPECT_NE(reused.GetGeneration(), handle.GetGeneration());
    manager.Activate(reused);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::UNLOADED);
    NTest::ExpectError(NCommon::EError::ALREADY_EXISTS, [&] {
        static_cast<void>(manager.RegisterScene(std::make_unique<NScene::Scene>("collision", SECOND_SCENE)));
    });
    manager.Unload(reused);
    const NScene::SceneHandle reload = manager.CreateScene("reload", FIRST_SCENE);
    manager.Activate(reload);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
    EXPECT_EQ(retained->ResolveObject(LOCAL_ID).Status, NScene::EObjectResolveStatus::LOADED);
}

TEST(SceneIdentity, RegistrationFailurePreservesNewAndPreviouslyKnownIdentities) {
    NScene::SceneManager manager;
    EXPECT_THROW(NScene::SceneManagerRegistrationTestAccess::FailRegistration(manager, FIRST_SCENE), std::bad_alloc);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
    const NScene::SceneHandle first = manager.CreateScene("first", FIRST_SCENE);
    EXPECT_EQ(first.GetSlotIndex(), 0u);
    EXPECT_EQ(first.GetGeneration(), 1u);
    manager.Unload(first);
    EXPECT_THROW(NScene::SceneManagerRegistrationTestAccess::FailRegistration(manager, FIRST_SCENE), std::bad_alloc);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::UNLOADED);
    EXPECT_FALSE(manager.IsRegistered(first));
    EXPECT_THROW(NScene::SceneManagerRegistrationTestAccess::FailRegistration(manager, SECOND_SCENE), std::bad_alloc);
    EXPECT_EQ(manager.ResolveObject({SECOND_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
    const NScene::SceneHandle retry = manager.CreateScene("retry", FIRST_SCENE);
    EXPECT_EQ(retry.GetSlotIndex(), first.GetSlotIndex());
    EXPECT_EQ(retry.GetGeneration(), first.GetGeneration() + 1);
    manager.Activate(retry);
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::MISSING);
}

TEST(SceneIdentity, LookupIsOwnerPhaseOnly) {
    NScene::SceneManager manager;
    const NScene::SceneHandle handle = manager.CreateScene("thread", FIRST_SCENE);
    manager.Activate(handle);
    auto scene = manager.Acquire(handle);
    const NEcs::EntityRef object = scene->CreatePersistentEntity(LOCAL_ID);
    scene->CommitPending();
    auto worker = std::async(std::launch::async, [&] {
        NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(scene->ResolveObject(LOCAL_ID)); });
        NTest::ExpectError(NCommon::EError::INVALID_STATE,
                           [&] { static_cast<void>(manager.ResolveObject({FIRST_SCENE, LOCAL_ID})); });
        NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { scene->BindObject(NEXT_ID, object.GetReference()); });
    });
    worker.get();
    EXPECT_EQ(manager.ResolveObject({FIRST_SCENE, LOCAL_ID}).Status, NScene::EObjectResolveStatus::LOADED);
}

void ExpectIdentityPhaseRejected(NScene::Scene& scene, NEcs::EntityReference entity) {
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(scene.ResolveObject(LOCAL_ID)); });
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(scene.FindObjectId(entity)); });
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { scene.ReserveObjectIds(std::vector{NEXT_ID}); });
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { scene.BindObject(NEXT_ID, entity); });
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { scene.ForgetDestroyedObject(LOCAL_ID); });
    NTest::ExpectError(NCommon::EError::INVALID_STATE,
                       [&] { static_cast<void>(scene.CreatePersistentEntity(NEXT_ID)); });
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] {
        scene.ReserveRemappedObjectIds(
                std::vector<std::pair<NScene::PersistentObjectId, NScene::PersistentObjectId>>{{LOCAL_ID, NEXT_ID}});
    });
}

struct IdentityCommitProbe {
    IdentityCommitProbe(NScene::Scene* scene, NEcs::EntityReference entity) {
        ExpectIdentityPhaseRejected(*scene, entity);
    }
};

TEST(SceneIdentity, PreparedActiveAndCommitPhasesRejectBeforeMutation) {
    auto scene = std::make_shared<NScene::Scene>("phase", FIRST_SCENE);
    const auto entity = scene->CreatePersistentEntity(LOCAL_ID).GetReference();
    scene->CommitPending();
    auto world = std::shared_ptr<NEcs::World>{scene, &scene->GetWorld()};
    NCommon::TaskSystem tasks{1};
    std::promise<NEcs::NInternal::SystemRunOutcome> finished;
    auto prepared =
            NEcs::NInternal::PrepareSystems(world, tasks, [&](const NEcs::NInternal::SystemRunOutcome& outcome) {
                finished.set_value(outcome);
            });
    ExpectIdentityPhaseRejected(*scene, entity);
    prepared.GetHandle().RequestCancel();
    prepared.Start();
    EXPECT_EQ(finished.get_future().get().Status, NEcs::NInternal::ESystemRunStatus::CANCELLED);
    world->RegisterSystem({}, [&](NEcs::World&) { ExpectIdentityPhaseRejected(*scene, entity); });
    world->RunSystems();
    world->QueueAddComponent<IdentityCommitProbe>(entity, scene.get(), entity);
    world->ApplyDeferredStructuralChanges();
    scene->CommitPending();
    EXPECT_EQ(world->GetAliveEntityCount(), 1u);
    EXPECT_EQ(scene->ResolveObject(LOCAL_ID).Status, NScene::EObjectResolveStatus::LOADED);
    EXPECT_EQ(scene->ResolveObject(NEXT_ID).Status, NScene::EObjectResolveStatus::MISSING);
    static_cast<void>(scene->CreatePersistentEntity(NEXT_ID));
    scene->CommitPending();
    EXPECT_EQ(world->GetAliveEntityCount(), 2u);
}

} // namespace

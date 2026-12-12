#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <GraphicsEngine/ecs/system_context.h>
#include <GraphicsEngine/lib/thread/task/task_system.h>
#include <GraphicsEngine/scene/scene.h>
#include <ecs/internal/system_run.h>
#include <gtest/gtest.h>
#include <tests/common/test_error.h>

namespace {

struct Position {
    double Value = 0.0;
};
struct Velocity {
    double Value = 0.0;
};
struct Hidden {};

using MovementAccess = NEcs::NSystem::Access<NEcs::NSystem::Write<Position>, NEcs::NSystem::Read<Velocity>>;
using MovementContext = NEcs::NSystem::SystemContext<MovementAccess>;
using Selection = decltype(std::declval<MovementContext&>().Query<Position, Velocity>());
using Row = std::ranges::range_value_t<Selection>;

template<typename TContext>
concept CanQueryHidden = requires(TContext& context) { context.template Query<Hidden>(); };

static_assert(!CanQueryHidden<MovementContext>);
static_assert(std::is_same_v<std::tuple_element_t<1, Row>, Position&>);
static_assert(std::is_same_v<std::tuple_element_t<2, Row>, const Velocity&>);
static_assert(std::is_same_v<decltype(std::declval<MovementContext&>().Get<Velocity>(NEcs::EntityReference{})),
                             const Velocity&>);
static_assert(
        std::is_same_v<decltype(std::declval<MovementContext&>().Get<Position>(NEcs::EntityReference{})), Position&>);

class MovementSystem {
public:
    using Access = MovementAccess;
    static constexpr auto PHASE = NEcs::NSystem::ESystemPhase::UPDATE;

    MovementSystem(std::optional<MovementContext>& saved,
                   std::optional<Selection>& query,
                   NEcs::EntityRef& entity,
                   bool fail)
        : m_saved(saved)
        , m_query(query)
        , m_entity(entity)
        , m_fail(fail) {
    }

    void Update(MovementContext& context) {
        EXPECT_DOUBLE_EQ(context.DeltaTime(), 0.25);
        m_saved = context;
        m_query = context.Query<Position, Velocity>();
        for (auto [entity, position, velocity]: *m_query) {
            EXPECT_EQ(&context.Get<Position>(entity.GetReference()), &position);
            EXPECT_EQ(&context.Get<Velocity>(entity.GetReference()), &velocity);
            NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT,
                               [&] { static_cast<void>(entity.GetComponent<Velocity>()); });
            NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT,
                               [&] { static_cast<void>(entity.HasComponent<Hidden>()); });
            position.Value += velocity.Value * context.DeltaTime();
            m_entity = context.GetEntity(entity.GetReference());
            entity.Disable();
            EXPECT_TRUE(entity.IsEnabled());
        }
        unsigned visited = 0;
        context.ForEach<Position, Velocity>([&](const NEcs::EntityRef&, Position& position, const Velocity& velocity) {
            EXPECT_DOUBLE_EQ(position.Value, 3.0);
            EXPECT_DOUBLE_EQ(velocity.Value, 8.0);
            ++visited;
        });
        EXPECT_EQ(visited, 1U);
        if (m_fail) {
            throw std::runtime_error{"typed system failure"};
        }
    }

private:
    std::optional<MovementContext>& m_saved;
    std::optional<Selection>& m_query;
    NEcs::EntityRef& m_entity;
    bool m_fail;
};

TEST(TypedSystems, AccessAndLifetimeMatchForSerialAndAsyncRuns) {
    for (unsigned workers: {0U, 1U, 2U, 8U}) {
        for (bool fail: {false, true}) {
            NScene::Scene scene;
            auto entity = scene.CreateEntity().AddComponent<Position>(1.0).AddComponent<Velocity>(8.0);
            std::optional<MovementContext> saved;
            std::optional<Selection> query;
            NEcs::EntityRef scoped;
            scene.AddSystem<MovementSystem>(saved, query, scoped, fail);
            auto run = [&] {
                if (workers == 0) {
                    scene.GetWorld().RunSystems(0.25);
                } else {
                    NCommon::TaskSystem tasks{workers};
                    scene.GetWorld().RunSystems(tasks, 0.25);
                }
            };
            if (fail) {
                EXPECT_THROW(run(), std::runtime_error);
            } else {
                EXPECT_NO_THROW(run());
            }
            EXPECT_DOUBLE_EQ(entity.GetComponent<Position>().Value, 3.0);
            EXPECT_EQ(entity.IsEnabled(), fail);
            ASSERT_TRUE(saved);
            ASSERT_TRUE(query);
            NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(saved->DeltaTime()); });
            NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(query->begin()); });
            NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(scoped.IsEnabled()); });
            EXPECT_NO_THROW(scene.CommitPending());
        }
    }
}

using CreateAccess = NEcs::NSystem::Access<NEcs::NSystem::Write<Position>>;
using CreateContext = NEcs::NSystem::SystemContext<CreateAccess>;

class CreateSystem {
public:
    using Access = CreateAccess;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 1;

    explicit CreateSystem(NEcs::EntityRef& created)
        : m_created(created) {
    }

    void Update(CreateContext& context) {
        m_created = context.CreateEntity().AddComponent<Position>(12.0);
        EXPECT_TRUE(m_created.IsPending());
        EXPECT_FALSE(m_created.TryGetComponent<Position>());
    }

private:
    NEcs::EntityRef& m_created;
};

class ExhaustCreateSystem {
public:
    using Access = CreateAccess;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 1;

    explicit ExhaustCreateSystem(NEcs::EntityRef& created)
        : m_created(created) {
    }

    void Update(CreateContext& context) {
        m_created = context.CreateEntity();
        static_cast<void>(context.CreateEntity());
    }

private:
    NEcs::EntityRef& m_created;
};

class NamedCreateSystem {
public:
    using Access = CreateAccess;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 1;

    NamedCreateSystem(NScene::Scene& scene, NEcs::EntityReference& created)
        : m_scene(scene)
        , m_created(created) {
    }

    void Update(CreateContext&) {
        m_created = m_scene.CreateEntity("from system").AddComponent<Position>(4.0).GetReference();
    }

private:
    NScene::Scene& m_scene;
    NEcs::EntityReference& m_created;
};

class NoCreateSystem {
public:
    using Access = CreateAccess;
    using Before = NEcs::NSystem::Before<CreateSystem>;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 3;

    void Update(CreateContext&) {
    }
};

TEST(TypedSystems, ReservedCreatesPublishAfterUpdateAndExhaustionRollsBack) {
    for (unsigned workers: {0U, 1U, 2U, 8U}) {
        NScene::Scene scene;
        NEcs::EntityRef created;
        scene.AddSystem<CreateSystem>(created);
        if (workers == 0) {
            scene.GetWorld().RunSystems();
        } else {
            NCommon::TaskSystem tasks{workers};
            scene.GetWorld().RunSystems(tasks);
        }
        const auto published = scene.GetWorld().GetEntityRef(created.GetReference());
        EXPECT_DOUBLE_EQ(published.GetComponent<Position>().Value, 12.0);
        EXPECT_EQ(scene.GetWorld().GetAliveEntityCount(), 1U);

        NScene::Scene failing;
        NEcs::EntityRef cancelled;
        failing.AddSystem<ExhaustCreateSystem>(cancelled);
        const auto run = [&] {
            if (workers == 0) {
                failing.GetWorld().RunSystems();
            } else {
                NCommon::TaskSystem tasks{workers};
                failing.GetWorld().RunSystems(tasks);
            }
        };
        NTest::ExpectError(NCommon::EError::INVALID_STATE, run);
        EXPECT_EQ(failing.GetWorld().GetAliveEntityCount(), 0U);
        NTest::ExpectError(NCommon::EError::INVALID_STATE,
                           [&] { static_cast<void>(failing.GetWorld().GetEntityRef(cancelled.GetReference())); });
        EXPECT_FALSE(failing.GetWorld().IsExecutionPoisoned());
    }
}

TEST(TypedSystems, SystemCreatesHaveStableIdentitiesAcrossRegistrationOrder) {
    std::optional<std::pair<NEcs::Entity, NEcs::Entity>> baseline;
    for (unsigned workers: {1U, 2U, 8U}) {
        for (bool reverse: {false, true}) {
            NScene::Scene scene;
            NEcs::EntityRef first;
            NEcs::EntityReference second;
            if (reverse) {
                scene.AddSystem<NamedCreateSystem>(scene, second);
                scene.AddSystem<CreateSystem>(first);
            } else {
                scene.AddSystem<CreateSystem>(first);
                scene.AddSystem<NamedCreateSystem>(scene, second);
            }
            NCommon::TaskSystem tasks{workers};
            scene.GetWorld().RunSystems(tasks);
            const auto entities = std::pair{first.GetReference().Identity, second.Identity};
            if (!baseline) {
                baseline = entities;
            } else {
                EXPECT_EQ(entities, *baseline);
            }
            EXPECT_DOUBLE_EQ(scene.GetWorld().GetEntityRef(second).GetComponent<Position>().Value, 4.0);
            EXPECT_EQ(scene.GetWorld().GetEntityRef(second).GetComponent<NEcs::NameComponent>().Value, "from system");
        }
    }
}

class ProducerOrder {
public:
    void BeforeCreate(bool first) {
        if (first) {
            Wait(m_secondEntered);
        } else {
            m_secondEntered.set_value();
            Wait(m_firstQueued);
        }
    }

    void AfterCreate(bool first) {
        if (first) {
            m_firstQueued.set_value();
        }
    }

private:
    static void Wait(std::promise<void>& signal) {
        if (signal.get_future().wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
            throw std::runtime_error{"independent producers did not overlap"};
        }
    }

private:
    std::promise<void> m_secondEntered;
    std::promise<void> m_firstQueued;
};

template<typename TComponent>
class IndependentProducer {
public:
    using Access = NEcs::NSystem::Access<NEcs::NSystem::Write<TComponent>>;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 1;

    IndependentProducer(ProducerOrder& order, NEcs::EntityReference& created, bool first, double value)
        : m_order(order)
        , m_created(created)
        , m_first(first)
        , m_value(value) {
    }

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        // The first create runs only after the other producer has entered Update.
        m_order.BeforeCreate(m_first);
        m_created = context.CreateEntity().template AddComponent<TComponent>(m_value).GetReference();
        m_order.AfterCreate(m_first);
    }

private:
    ProducerOrder& m_order;
    NEcs::EntityReference& m_created;
    bool m_first;
    double m_value;
};

TEST(TypedSystems, OverlappingProducersKeepIdentitiesAcrossOppositeCreateOrders) {
    std::optional<std::pair<NEcs::Entity, NEcs::Entity>> baseline;
    for (unsigned workers: {2U, 8U}) {
        for (bool positionFirst: {true, false}) {
            SCOPED_TRACE(testing::Message{} << "workers=" << workers << ", positionFirst=" << positionFirst);
            ProducerOrder order;
            NEcs::EntityReference position;
            NEcs::EntityReference velocity;
            NScene::Scene scene;
            scene.AddSystem<IndependentProducer<Position>>(order, position, positionFirst, 12.0);
            scene.AddSystem<IndependentProducer<Velocity>>(order, velocity, !positionFirst, 8.0);
            NCommon::TaskSystem tasks{workers};
            scene.GetWorld().RunSystems(tasks);
            const auto entities = std::pair{position.Identity, velocity.Identity};
            EXPECT_NE(entities.first, entities.second);
            if (baseline) {
                EXPECT_EQ(entities, *baseline);
            } else {
                baseline = entities;
            }
            EXPECT_DOUBLE_EQ(scene.GetWorld().GetEntityRef(position).GetComponent<Position>().Value, 12.0);
            EXPECT_DOUBLE_EQ(scene.GetWorld().GetEntityRef(velocity).GetComponent<Velocity>().Value, 8.0);
        }
    }
}

class GatedCreateSystem {
public:
    using Access = CreateAccess;
    static constexpr std::uint32_t MAX_ENTITY_CREATES = 2;

    GatedCreateSystem(std::promise<void>& queued, std::shared_future<void> release, NEcs::EntityReference& created)
        : m_queued(queued)
        , m_release(std::move(release))
        , m_created(created) {
    }

    void Update(CreateContext& context) {
        m_created = context.CreateEntity().AddComponent<Position>(12.0).GetReference();
        if (!m_hasQueued.exchange(true)) {
            m_queued.set_value();
        }
        if (m_release.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
            throw std::runtime_error{"cancelled producer was not released"};
        }
    }

private:
    std::promise<void>& m_queued;
    std::atomic_bool m_hasQueued = false;
    std::shared_future<void> m_release;
    NEcs::EntityReference& m_created;
};

TEST(TypedSystems, ActiveCancellationAfterEnqueueDiscardsAndReleasesReservations) {
    for (unsigned workers: {1U, 2U, 8U}) {
        std::promise<void> queued;
        auto queuedFuture = queued.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future().share();
        NEcs::EntityReference created;
        auto scene = std::make_shared<NScene::Scene>();
        auto world = std::shared_ptr<NEcs::World>{scene, &scene->GetWorld()};
        const NEcs::Entity recyclable = world->CreateEntity();
        world->DestroyEntity(recyclable);
        scene->AddSystem<GatedCreateSystem>(queued, releaseFuture, created);
        NCommon::TaskSystem tasks{workers};
        // The completion callback may run while TaskSystem drains after a test timeout.
        auto finished = std::make_shared<std::promise<NEcs::NInternal::SystemRunOutcome>>();
        auto finishedFuture = finished->get_future();
        auto prepared = NEcs::NInternal::PrepareSystems(world, tasks, [finished](const auto& outcome) {
            finished->set_value(outcome);
        });
        auto handle = prepared.GetHandle();
        prepared.Start();
        const bool enqueued = queuedFuture.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
        if (enqueued) {
            handle.RequestCancel();
        }
        release.set_value();
        ASSERT_TRUE(enqueued);
        ASSERT_EQ(finishedFuture.wait_for(std::chrono::seconds{5}), std::future_status::ready);
        EXPECT_EQ(finishedFuture.get().Status, NEcs::NInternal::ESystemRunStatus::CANCELLED);
        EXPECT_EQ(world->GetAliveEntityCount(), 0U);
        const NEcs::EntityReference cancelled = created;
        EXPECT_EQ(cancelled.Identity.Index, recyclable.Index);
        NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(world->GetEntityRef(cancelled)); });
        // Immediate creation rejects any outstanding deferred reservations.
        const NEcs::Entity reused = world->CreateEntity();
        EXPECT_EQ(reused.Index, cancelled.Identity.Index);
        EXPECT_NE(reused.Generation, cancelled.Identity.Generation);
        world->DestroyEntity(reused);
        world->RunSystems(tasks);
        EXPECT_EQ(world->GetAliveEntityCount(), 1U);
        EXPECT_DOUBLE_EQ(world->GetEntityRef(created).GetComponent<Position>().Value, 12.0);
        EXPECT_FALSE(world->IsExecutionPoisoned());
    }
}

TEST(TypedSystems, UnusedReservationsDoNotLeaveHolesOrBlockNextRun) {
    NScene::Scene scene;
    NEcs::EntityRef created;
    scene.AddSystem<NoCreateSystem>();
    scene.AddSystem<CreateSystem>(created);
    NCommon::TaskSystem tasks{2};
    scene.GetWorld().RunSystems(tasks);
    EXPECT_EQ(scene.GetWorld().GetAliveEntityCount(), 1U);
    EXPECT_DOUBLE_EQ(scene.GetWorld().GetEntityRef(created.GetReference()).GetComponent<Position>().Value, 12.0);
    scene.GetWorld().RunSystems(tasks);
    EXPECT_EQ(scene.GetWorld().GetAliveEntityCount(), 2U);
}

TEST(TypedSystems, CancelBeforePublicationReleasesSystemReservations) {
    auto scene = std::make_shared<NScene::Scene>();
    NEcs::EntityRef created;
    scene->AddSystem<CreateSystem>(created);
    NCommon::TaskSystem tasks{1};
    std::promise<NEcs::NInternal::SystemRunOutcome> finished;
    auto world = std::shared_ptr<NEcs::World>{scene, &scene->GetWorld()};
    auto prepared =
            NEcs::NInternal::PrepareSystems(world, tasks, [&](const NEcs::NInternal::SystemRunOutcome& outcome) {
                finished.set_value(outcome);
            });
    prepared.GetHandle().RequestCancel();
    prepared.Start();
    EXPECT_EQ(finished.get_future().get().Status, NEcs::NInternal::ESystemRunStatus::CANCELLED);
    EXPECT_EQ(world->GetAliveEntityCount(), 0U);
    world->RunSystems(tasks);
    EXPECT_EQ(world->GetAliveEntityCount(), 1U);
}

constexpr std::uint32_t LARGE_QUERY_COUNT = 16384;

struct LargeQuerySystem {
    using Access = MovementAccess;

    static void Update(MovementContext& context) {
        std::uint32_t visited = 0;
        for (auto [entity, position, velocity]: context.Query<Position, Velocity>().IncludeDisabled()) {
            EXPECT_EQ(&context.Get<Position>(entity.GetReference()), &position);
            EXPECT_EQ(&context.Get<Velocity>(entity.GetReference()), &velocity);
            position.Value = velocity.Value;
            ++visited;
        }
        EXPECT_EQ(visited, LARGE_QUERY_COUNT / 2);
        visited = 0;
        context.ForEach<Position, Velocity>([&](const NEcs::EntityRef&, Position& position, const Velocity& velocity) {
            EXPECT_DOUBLE_EQ(position.Value, velocity.Value);
            ++visited;
        });
        EXPECT_EQ(visited, LARGE_QUERY_COUNT / 2 - 2);
    }
};

TEST(TypedSystems, LargeSparseQueryPreservesMembershipAcrossRuns) {
    NScene::Scene scene;
    auto& world = scene.GetWorld();
    for (std::uint32_t index = 0; index < LARGE_QUERY_COUNT; ++index) {
        const auto entity = world.CreateEntity();
        world.AddComponent<Position>(entity);
        if (index % 2 == 0) {
            world.AddComponent<Velocity>(entity, static_cast<double>(index + 1));
            if (index == 0) {
                world.GetEntityRef(world.GetEntityReference(entity)).Disable();
            } else if (index == 2) {
                world.GetEntityRef(world.GetEntityReference(entity)).DisableComponent<Velocity>();
            }
        }
    }
    world.CommitPending();
    scene.AddSystem<LargeQuerySystem>();
    world.RunSystems();
    NCommon::TaskSystem tasks{2};
    world.RunSystems(tasks);
    std::uint32_t visited = 0;
    for (auto [entity, position, velocity]: world.Query<const Position, const Velocity>().IncludeDisabled()) {
        EXPECT_DOUBLE_EQ(position.Value, velocity.Value);
        ++visited;
    }
    EXPECT_EQ(visited, LARGE_QUERY_COUNT / 2);
}

using WriteAccess = NEcs::NSystem::Access<NEcs::NSystem::Write<Position>>;
using WriteContext = NEcs::NSystem::SystemContext<WriteAccess>;

template<int Number>
struct Writer {
    using Access = WriteAccess;
    void Update(WriteContext& context) {
        context.ForEach<Position>(
                [](const NEcs::EntityRef&, Position& position) { position.Value = position.Value * 10.0 + Number; });
    }
};

TEST(TypedSystems, ConflictOrderDoesNotDependOnRegistrationOrWorkerCount) {
    std::optional<double> expected;
    for (unsigned workers: {0U, 1U, 2U, 8U}) {
        for (bool reverse: {false, true}) {
            NScene::Scene scene;
            auto entity = scene.CreateEntity().AddComponent<Position>();
            if (reverse) {
                scene.AddSystem<Writer<2>>();
                scene.AddSystem<Writer<1>>();
            } else {
                scene.AddSystem<Writer<1>>();
                scene.AddSystem<Writer<2>>();
            }
            if (workers == 0) {
                scene.GetWorld().RunSystems();
            } else {
                NCommon::TaskSystem tasks{workers};
                scene.GetWorld().RunSystems(tasks);
            }
            const double value = entity.GetComponent<Position>().Value;
            EXPECT_TRUE(value == 12.0 || value == 21.0);
            if (!expected) {
                expected = value;
            }
            EXPECT_DOUBLE_EQ(value, *expected);
        }
    }
}

struct OrderedWriter {
    using Access = WriteAccess;
    using After = NEcs::NSystem::After<Writer<1>>;
    static void Update(WriteContext& context) {
        context.ForEach<Position>([](const NEcs::EntityRef&, Position& position) {
            EXPECT_DOUBLE_EQ(position.Value, 1.0);
            position.Value = 42.0;
        });
    }
};

struct CycleB;
struct CycleA {
    using Access = WriteAccess;
    using Before = NEcs::NSystem::Before<CycleB>;
    static void Update(WriteContext&) {
        ADD_FAILURE();
    }
};
struct CycleB {
    using Access = WriteAccess;
    using Before = NEcs::NSystem::Before<CycleA>;
    static void Update(WriteContext&) {
        ADD_FAILURE();
    }
};

TEST(TypedSystems, ExplicitDependenciesAndCyclesUseExistingGraph) {
    for (unsigned workers: {1U, 2U, 8U}) {
        NScene::Scene scene;
        auto entity = scene.CreateEntity().AddComponent<Position>();
        scene.AddSystem<OrderedWriter>();
        scene.AddSystem<Writer<1>>();
        NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { scene.AddSystem<Writer<1>>(); });
        NCommon::TaskSystem tasks{workers};
        scene.GetWorld().RunSystems(tasks);
        EXPECT_DOUBLE_EQ(entity.GetComponent<Position>().Value, 42.0);

        NScene::Scene cyclic;
        cyclic.AddSystem<CycleA>();
        cyclic.AddSystem<CycleB>();
        NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { cyclic.GetWorld().RunSystems(tasks); });
    }
}

TEST(TypedSystems, LegacyCallbacksCanCoexistAndPreparedCancelDoesNotInvokeSystems) {
    auto scene = std::make_shared<NScene::Scene>();
    auto entity = scene->CreateEntity().AddComponent<Position>();
    scene->GetWorld().RegisterSystem({}, [&](NEcs::World& world) {
        world.GetComponent<Position>(entity.GetReference().Identity).Value = 5.0;
    });
    scene->AddSystem<Writer<1>>();
    NCommon::TaskSystem tasks{2};
    scene->GetWorld().RunSystems(tasks);
    EXPECT_DOUBLE_EQ(entity.GetComponent<Position>().Value, 51.0);

    auto world = std::shared_ptr<NEcs::World>{scene, &scene->GetWorld()};
    std::promise<NEcs::NInternal::SystemRunOutcome> done;
    auto future = done.get_future();
    auto prepared = NEcs::NInternal::PrepareSystems(world, tasks, [&](const auto& result) { done.set_value(result); });
    prepared.GetHandle().RequestCancel();
    prepared.Start();
    ASSERT_EQ(future.wait_for(std::chrono::seconds{2}), std::future_status::ready);
    EXPECT_EQ(future.get().Status, NEcs::NInternal::ESystemRunStatus::CANCELLED);
    EXPECT_DOUBLE_EQ(entity.GetComponent<Position>().Value, 51.0);
}

} // namespace

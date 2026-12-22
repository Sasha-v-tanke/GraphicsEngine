#pragma once

#include <algorithm>
#include <stdexcept>
#include <vector>

#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/ecs/system_context.h>
#include <GraphicsEngine/scene/scene.h>

namespace NEcsSample {

struct Position {
    int Value = 0;
};

struct Velocity {
    int Value = 0;
};

class Health {
public:
    explicit Health(int value)
        : m_value(value) {
    }

    void Damage(int amount) {
        m_value -= amount;
    }

    int GetValue() const {
        return m_value;
    }

private:
    int m_value;
};

inline void Require(bool condition) {
    if (!condition) {
        throw std::runtime_error("ECS sample invariant failed");
    }
}

class MovementSystem {
public:
    using Access = NEcs::NSystem::Access<NEcs::NSystem::Write<Position>, NEcs::NSystem::Read<Velocity>>;

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        std::vector<NEcs::EntityReference> range;
        std::vector<NEcs::EntityReference> callbacks;
        for (auto [entity, position, velocity]: context.Query<Position, Velocity>()) {
            range.push_back(entity.GetReference());
            position.Value += velocity.Value;
        }
        context.ForEach<Position, Velocity>(
                [&callbacks](const NEcs::EntityRef& entity, Position&, const Velocity&) {
                    callbacks.push_back(entity.GetReference());
                });
        Require(std::is_permutation(range.begin(), range.end(), callbacks.begin(), callbacks.end()));
    }
};

inline void RunScenario(NScene::Scene& scene) {
    NEcs::EntityRef mover = scene.CreateEntity("mover")
                                    .AddComponent<Position>(Position{3})
                                    .AddComponent<Velocity>(Velocity{4})
                                    .AddComponent<Health>(10);
    NEcs::EntityRef stationary = scene.CreateEntity("stationary")
                                         .AddComponent<Position>(Position{20})
                                         .AddComponent<Health>(15);
    Require(mover.IsPending() && !mover.IsAlive() && !mover.HasComponent<Health>());
    Require(stationary.IsPending() && !stationary.IsAlive());

    scene.AddSystem<MovementSystem>();
    scene.CommitPending();
    Require(mover.IsAlive() && stationary.IsAlive());
    mover.GetComponent<Health>().Damage(2);
    Require(mover.GetComponent<Health>().GetValue() == 8);

    scene.GetWorld().RunSystems();
    Require(mover.GetComponent<Position>().Value == 7);
    Require(stationary.GetComponent<Position>().Value == 20);

    mover.DisableComponent<Velocity>();
    Require(mover.IsComponentEnabled<Velocity>());
    scene.CommitPending();
    Require(!mover.IsComponentEnabled<Velocity>());
    scene.GetWorld().RunSystems();
    Require(mover.GetComponent<Position>().Value == 7);

    mover.EnableComponent<Velocity>();
    scene.CommitPending();
    scene.GetWorld().RunSystems();
    Require(mover.GetComponent<Position>().Value == 11);

    mover.RemoveComponent<Velocity>();
    stationary.Destroy();
    Require(mover.HasComponent<Velocity>() && stationary.IsAlive());
    scene.CommitPending();
    Require(!mover.HasComponent<Velocity>() && !stationary.IsAlive());
    scene.GetWorld().RunSystems();
    Require(mover.GetComponent<Position>().Value == 11);

    mover.Destroy();
    scene.CommitPending();
    Require(!mover.IsAlive());
}

} // namespace NEcsSample

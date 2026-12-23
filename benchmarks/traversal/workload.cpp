#include "workload.h"
#include "workload_metrics.h"

#include <array>
#include <cstdint>

#include <benchmark/benchmark.h>

#include <GraphicsEngine/scene/scene.h>
#include <lib/thread/task/task_system.h>

namespace NEcsWorkload {
namespace {

void BM_EcsWorkloadScan(benchmark::State& state) {
    NEcs::World world;
    const std::size_t count = static_cast<std::size_t>(state.range(0));
    const auto rows = Generate(count, static_cast<EDensity>(state.range(1)), static_cast<unsigned>(state.range(2)));
    static_cast<void>(Populate(world, rows));
    const Reference expected = Expected(rows, 0);
    const NEcs::World& readWorld = world;
    std::uint64_t allocations = 0;
    for ([[maybe_unused]] auto _: state) {
        BeginAllocations();
        std::uint64_t sum = 0;
        std::uint64_t matches = 0;
        if (state.range(3) == 0) {
            readWorld.Query<Component<0>, Component<1>>(
                    [&](NEcs::Entity, const Component<0>& first, const Component<1>& second) {
                        sum += first.Value + second.Value;
                        ++matches;
                    });
        } else {
            for (auto [entity, first, second]: readWorld.Query<Component<0>, Component<1>>()) {
                sum += first.Value + second.Value;
                ++matches;
            }
        }
        benchmark::DoNotOptimize(sum);
        allocations += EndAllocations();
        state.PauseTiming();
        const bool valid = matches == expected.Count && sum == expected.Sum + expected.Delta;
        state.ResumeTiming();
        if (!valid) {
            state.SkipWithError("ECS workload scan mismatch");
            break;
        }
    }
    ReportAllocations(state, allocations);
    ReportMemory(state);
    state.SetItemsProcessed(state.iterations() * count);
    state.counters["matches"] = static_cast<double>(expected.Count);
}

void BM_EcsWorkloadMixed(benchmark::State& state) {
    std::array<Reference, 4> actual{};
    NScene::Scene scene;
    NEcs::World& world = scene.GetWorld();
    const std::size_t count = static_cast<std::size_t>(state.range(0));
    const unsigned mix = static_cast<unsigned>(state.range(2));
    const auto rows = Generate(count, static_cast<EDensity>(state.range(1)), mix);
    static_cast<void>(Populate(world, rows));
    std::array<Reference, 4> expected{};
    std::uint64_t matches = 0;
    for (unsigned index = 0; index < mix / 2; ++index) {
        expected[index] = Expected(rows, index * 2);
        matches += expected[index].Count;
    }
    // Disjoint component pairs permit independent systems; no worker waits or artificial threads.
    scene.AddSystem<MixedSystem<0>>(actual[0]);
    if (mix >= 4) {
        scene.AddSystem<MixedSystem<2>>(actual[1]);
    }
    if (mix == 8) {
        scene.AddSystem<MixedSystem<4>>(actual[2]);
        scene.AddSystem<MixedSystem<6>>(actual[3]);
    }
    NCommon::TaskSystem tasks{static_cast<std::size_t>(state.range(3))};
    std::uint64_t allocations = 0;
    for ([[maybe_unused]] auto _: state) {
        BeginAllocations();
        world.RunSystems(tasks);
        allocations += EndAllocations();
        state.PauseTiming();
        bool valid = true;
        for (unsigned index = 0; index < mix / 2; ++index) {
            expected[index].Sum += expected[index].Delta;
            valid = valid && actual[index].Count == expected[index].Count && actual[index].Sum == expected[index].Sum &&
                    actual[index].Delta == expected[index].Delta;
        }
        state.ResumeTiming();
        if (!valid) {
            state.SkipWithError("ECS workload mixed system mismatch");
            break;
        }
    }
    ReportAllocations(state, allocations);
    ReportMemory(state);
    state.SetItemsProcessed(state.iterations() * count * (mix / 2));
    state.counters["matches"] = static_cast<double>(matches);
}

void BM_EcsWorkloadStructural(benchmark::State& state) {
    NEcs::World world;
    const std::size_t count = static_cast<std::size_t>(state.range(0));
    const auto rows = Generate(count, static_cast<EDensity>(state.range(1)), static_cast<unsigned>(state.range(2)));
    const auto entities = Populate(world, rows);
    const bool churn = state.range(3) == 0;
    bool reverse = false;
    std::uint64_t allocations = 0;
    for ([[maybe_unused]] auto _: state) {
        BeginAllocations();
        if (churn) {
            Churn(world, entities, rows, reverse);
        } else {
            ToggleEnabled(world, entities, rows, reverse);
        }
        allocations += EndAllocations();
        state.PauseTiming();
        bool valid = true;
        for (std::size_t index = 0; index < count; ++index) {
            const bool present = (rows[index].Mask & 1U) != 0;
            const auto entity = world.GetEntityReference(entities[index]);
            if (churn) {
                valid = valid && world.HasComponent<Component<0>>(entities[index]) == (present == reverse);
            } else {
                valid = valid && world.IsEntityEnabled(entity) == (rows[index].Enabled == reverse);
                if (present) {
                    valid = valid && world.IsComponentEnabled<Component<0>>(entity) == reverse;
                }
            }
        }
        reverse = !reverse;
        state.ResumeTiming();
        if (!valid) {
            state.SkipWithError("ECS workload structural mismatch");
            break;
        }
    }
    ReportAllocations(state, allocations);
    ReportMemory(state);
    state.SetItemsProcessed(state.iterations() * count);
}

void BM_EcsWorkloadHierarchy(benchmark::State& state) {
    NEcs::World world;
    const std::size_t count = static_cast<std::size_t>(state.range(0));
    const auto rows = Generate(count, static_cast<EDensity>(state.range(1)), static_cast<unsigned>(state.range(2)));
    const auto entities = Populate(world, rows);
    BuildHierarchy(world, entities);
    const auto topology = world.AcquireTopologySnapshot();
    std::uint64_t allocations = 0;
    for ([[maybe_unused]] auto _: state) {
        BeginAllocations();
        std::uint64_t matches = 0;
        for (std::size_t index = 0; index < count; ++index) {
            for (const auto child: topology.GetChildren(world.GetEntityReference(entities[index]))) {
                benchmark::DoNotOptimize(child);
                ++matches;
            }
        }
        allocations += EndAllocations();
        state.PauseTiming();
        const bool valid = matches == count - 1;
        state.ResumeTiming();
        if (!valid) {
            state.SkipWithError("ECS workload hierarchy mismatch");
            break;
        }
    }
    ReportAllocations(state, allocations);
    ReportMemory(state);
    state.SetItemsProcessed(state.iterations() * count);
}

BENCHMARK(BM_EcsWorkloadStructural)
        ->ArgsProduct({{1000, 10000, 100000, 1000000}, {0, 1, 2}, {2, 4, 8}, {0, 1}})
        ->UseRealTime();
BENCHMARK(BM_EcsWorkloadHierarchy)->ArgsProduct({{1000, 10000, 100000, 1000000}, {0, 1, 2}, {2, 4, 8}})->UseRealTime();

BENCHMARK(BM_EcsWorkloadScan)
        ->ArgsProduct({{1000, 10000, 100000, 1000000}, {0, 1, 2}, {2, 4, 8}, {0, 1}})
        ->UseRealTime();
BENCHMARK(BM_EcsWorkloadMixed)
        ->ArgsProduct({{1000, 10000, 100000, 1000000}, {0, 1, 2}, {2, 4, 8}, {1, 2, 8}})
        ->UseRealTime();

} // namespace
} // namespace NEcsWorkload

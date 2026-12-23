#include "workload.h"

#include <array>
#include <cstdint>

#include <GraphicsEngine/scene/scene.h>
#include <benchmark/benchmark.h>
#include <lib/thread/task/task_system.h>

namespace NEcsWorkload {
namespace {

struct Reference {
    std::uint64_t Count = 0;
    std::uint64_t Sum = 0;
    std::uint64_t Delta = 0;
};

Reference Expected(const std::vector<Row>& rows, unsigned index) {
    Reference result;
    for (const Row& row: rows) {
        if (row.Enabled && (row.Mask & (3U << index)) == (3U << index)) {
            ++result.Count;
            result.Sum += row.Values[index];
            result.Delta += row.Values[index + 1];
        }
    }
    return result;
}

void BM_EcsWorkloadScan(benchmark::State& state) {
    NEcs::World world;
    const auto count = static_cast<std::size_t>(state.range(0));
    const auto rows = Generate(count, static_cast<EDensity>(state.range(1)), static_cast<unsigned>(state.range(2)));
    static_cast<void>(Populate(world, rows));
    const auto expected = Expected(rows, 0);
    const NEcs::World& readWorld = world;
    for ([[maybe_unused]] auto _: state) {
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
        state.PauseTiming();
        const bool valid = matches == expected.Count && sum == expected.Sum + expected.Delta;
        state.ResumeTiming();
        if (!valid) {
            state.SkipWithError("ECS workload scan mismatch");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * count);
    state.counters["matches"] = static_cast<double>(expected.Count);
}

template<unsigned Index>
class MixedSystem {
public:
    using Access = NEcs::NSystem::Access<NEcs::NSystem::Write<Component<Index>>,
                                         NEcs::NSystem::Read<Component<Index + 1>>>;
    using Context = NEcs::NSystem::SystemContext<Access>;

    explicit MixedSystem(Reference& result)
        : m_result(result) {
    }

    void Update(Context& context) {
        Reference result;
        for (auto [entity, first, second]: context.template Query<Component<Index>, Component<Index + 1>>()) {
            first.Value += second.Value;
            result.Sum += first.Value;
            result.Delta += second.Value;
            ++result.Count;
        }
        m_result = result;
    }

private:
    Reference& m_result;
};

void BM_EcsWorkloadMixed(benchmark::State& state) {
    std::array<Reference, 4> actual{};
    NScene::Scene scene;
    auto& world = scene.GetWorld();
    const auto count = static_cast<std::size_t>(state.range(0));
    const auto mix = static_cast<unsigned>(state.range(2));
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
    for ([[maybe_unused]] auto _: state) {
        world.RunSystems(tasks);
        state.PauseTiming();
        bool valid = true;
        for (unsigned index = 0; index < mix / 2; ++index) {
            expected[index].Sum += expected[index].Delta;
            valid = valid && actual[index].Count == expected[index].Count &&
                    actual[index].Sum == expected[index].Sum && actual[index].Delta == expected[index].Delta;
        }
        state.ResumeTiming();
        if (!valid) {
            state.SkipWithError("ECS workload mixed system mismatch");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * count * (mix / 2));
    state.counters["matches"] = static_cast<double>(matches);
}

BENCHMARK(BM_EcsWorkloadScan)
        ->ArgsProduct({{1000, 10000, 100000, 1000000}, {0, 1, 2}, {2, 4, 8}, {0, 1}})
        ->UseRealTime();
BENCHMARK(BM_EcsWorkloadMixed)
        ->ArgsProduct({{1000, 10000, 100000, 1000000}, {0, 1, 2}, {2, 4, 8}, {1, 2, 8}})
        ->UseRealTime();

} // namespace
} // namespace NEcsWorkload

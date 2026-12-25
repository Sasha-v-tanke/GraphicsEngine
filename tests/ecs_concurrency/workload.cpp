#include "../../benchmarks/traversal/workload.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

#include <GraphicsEngine/scene/scene.h>
#include <gtest/gtest.h>
#include <lib/thread/task/task_system.h>

namespace NEcsWorkload {
namespace {

TEST(EcsWorkload, StableGenerator) {
    std::uint64_t seed = 0;
    EXPECT_EQ(Next(seed), 0xe220a8397b1dcdafULL);
    EXPECT_EQ(Next(seed), 0x6e789e6aa1b965f4ULL);
    for (const EDensity density: {EDensity::EMPTY, EDensity::SPARSE, EDensity::DENSE}) {
        for (const unsigned mix: {2U, 4U, 8U}) {
            const auto rows = Generate(1000, density, mix);
            EXPECT_EQ(rows, Generate(1000, density, mix));
            EXPECT_NE(rows, Generate(1000, density, mix, DEFAULT_SEED + 1));
            const unsigned mask = (1U << mix) - 1;
            for (const Row& row: rows) {
                EXPECT_EQ(row.Mask & ~mask, 0U);
                if (density == EDensity::EMPTY) {
                    EXPECT_EQ(row.Mask, 0U);
                } else if (density == EDensity::DENSE) {
                    EXPECT_EQ(row.Mask, mask);
                }
            }
        }
    }
    EXPECT_THROW(Generate(1, EDensity::DENSE, 3), std::invalid_argument);
}

TEST(EcsWorkload, RangeAndLegacyMatchReference) {
    using Entry = std::tuple<std::uint32_t, std::uint64_t, std::uint64_t>;
    for (const EDensity density: {EDensity::EMPTY, EDensity::SPARSE, EDensity::DENSE}) {
        for (const unsigned mix: {2U, 4U, 8U}) {
            NEcs::World world;
            const auto rows = Generate(1000, density, mix);
            const auto entities = Populate(world, rows);
            ASSERT_EQ(world.GetAliveEntityCount(), rows.size());
            const NEcs::World& readWorld = world;
            for (const bool includeDisabled: {false, true}) {
                std::vector<Entry> expected;
                std::vector<Entry> range;
                std::vector<Entry> legacy;
                for (std::size_t index = 0; index < rows.size(); ++index) {
                    const Row& row = rows[index];
                    if ((row.Mask & 3U) == 3U && (includeDisabled || row.Enabled)) {
                        expected.emplace_back(entities[index].Index, row.Values[0], row.Values[1]);
                    }
                }
                const auto query = readWorld.Query<Component<0>, Component<1>>();
                for (auto [entity, first, second]: includeDisabled ? query.IncludeDisabled() : query.SkipDisabled()) {
                    range.emplace_back(entity.GetReference().Identity.Index, first.Value, second.Value);
                }
                readWorld.Query<Component<0>, Component<1>>(
                        [&legacy](NEcs::Entity entity, const Component<0>& first, const Component<1>& second) {
                            legacy.emplace_back(entity.Index, first.Value, second.Value);
                        },
                        includeDisabled ? NEcs::EQueryEnabledPolicy::INCLUDE_DISABLED
                                        : NEcs::EQueryEnabledPolicy::SKIP_DISABLED);
                std::sort(expected.begin(), expected.end());
                std::sort(range.begin(), range.end());
                std::sort(legacy.begin(), legacy.end());
                EXPECT_EQ(range, expected);
                EXPECT_EQ(legacy, expected);
            }
        }
    }
}

template<unsigned Index>
void CheckPair(const NEcs::World& world,
               const std::vector<NEcs::Entity>& entities,
               const std::vector<Row>& rows,
               unsigned iterations) {
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const Row& row = rows[index];
        const bool matches = row.Enabled && (row.Mask & (3U << Index)) == (3U << Index);
        if ((row.Mask & (1U << Index)) != 0) {
            EXPECT_EQ(world.GetComponent<Component<Index>>(entities[index]).Value,
                      row.Values[Index] + (matches ? iterations * row.Values[Index + 1] : 0));
        }
        if ((row.Mask & (2U << Index)) != 0) {
            EXPECT_EQ(world.GetComponent<Component<Index + 1>>(entities[index]).Value, row.Values[Index + 1]);
        }
    }
}

TEST(EcsWorkload, MixedWritesMatchEveryComponent) {
    for (const EDensity density: {EDensity::EMPTY, EDensity::SPARSE, EDensity::DENSE}) {
        for (const unsigned workers: {1U, 2U, 8U}) {
            std::array<Reference, 4> actual{};
            NScene::Scene scene;
            NEcs::World& world = scene.GetWorld();
            const auto rows = Generate(128, density, 8);
            const auto entities = Populate(world, rows);
            scene.AddSystem<MixedSystem<0>>(actual[0]);
            scene.AddSystem<MixedSystem<2>>(actual[1]);
            scene.AddSystem<MixedSystem<4>>(actual[2]);
            scene.AddSystem<MixedSystem<6>>(actual[3]);
            NCommon::TaskSystem tasks{workers};
            for (unsigned iteration = 1; iteration <= 3; ++iteration) {
                world.RunSystems(tasks);
                CheckPair<0>(world, entities, rows, iteration);
                CheckPair<2>(world, entities, rows, iteration);
                CheckPair<4>(world, entities, rows, iteration);
                CheckPair<6>(world, entities, rows, iteration);
            }
        }
    }
}

TEST(EcsWorkload, StructuralRoundTripAndHierarchy) {
    for (const EDensity density: {EDensity::EMPTY, EDensity::SPARSE, EDensity::DENSE}) {
        NEcs::World world;
        const auto rows = Generate(128, density, 8);
        const auto entities = Populate(world, rows);
        BuildHierarchy(world, entities);
        {
            const auto topology = world.AcquireTopologySnapshot();
            for (std::size_t index = 1; index < entities.size(); ++index) {
                EXPECT_EQ(topology.GetParent(world.GetEntityReference(entities[index])),
                          world.GetEntityReference(entities[(index - 1) / 4]));
            }
        }
        for (const bool reverse: {false, true}) {
            Churn(world, entities, rows, reverse);
            for (std::size_t index = 0; index < rows.size(); ++index) {
                const bool present = ((rows[index].Mask & 1U) != 0) == reverse;
                ASSERT_EQ(world.HasComponent<Component<0>>(entities[index]), present);
                if (present) {
                    EXPECT_EQ(world.GetComponent<Component<0>>(entities[index]).Value, rows[index].Values[0]);
                }
            }
        }
        for (const bool reverse: {false, true}) {
            ToggleEnabled(world, entities, rows, reverse);
            for (std::size_t index = 0; index < rows.size(); ++index) {
                const auto entity = world.GetEntityReference(entities[index]);
                EXPECT_EQ(world.IsEntityEnabled(entity), rows[index].Enabled == reverse);
                if ((rows[index].Mask & 1U) != 0) {
                    EXPECT_EQ(world.IsComponentEnabled<Component<0>>(entity), reverse);
                }
            }
        }
    }
}

} // namespace
} // namespace NEcsWorkload

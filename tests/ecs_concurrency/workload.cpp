#include "../../benchmarks/traversal/workload.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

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
    using Entry = std::pair<std::uint32_t, std::uint64_t>;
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
                        expected.emplace_back(entities[index].Index, row.Values[0] + row.Values[1]);
                    }
                }
                const auto query = readWorld.Query<Component<0>, Component<1>>();
                for (auto [entity, first, second]: includeDisabled ? query.IncludeDisabled() : query.SkipDisabled()) {
                    range.emplace_back(entity.GetReference().Identity.Index, first.Value + second.Value);
                }
                readWorld.Query<Component<0>, Component<1>>(
                        [&legacy](NEcs::Entity entity, const Component<0>& first, const Component<1>& second) {
                            legacy.emplace_back(entity.Index, first.Value + second.Value);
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

} // namespace
} // namespace NEcsWorkload

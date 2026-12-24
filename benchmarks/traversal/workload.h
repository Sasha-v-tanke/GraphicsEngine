#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include <GraphicsEngine/ecs/system_context.h>
#include <GraphicsEngine/ecs/world.h>

namespace NEcsWorkload {

enum class EDensity {
    EMPTY,
    SPARSE,
    DENSE,
};

constexpr std::uint64_t DEFAULT_SEED = 86;

template<std::size_t Index>
struct Component {
    std::uint64_t Value = 0;
};

struct Row {
    std::array<std::uint64_t, 8> Values{};
    std::uint8_t Mask = 0;
    bool Enabled = true;

    bool operator==(const Row&) const = default;
};

// SplitMix64: unsigned arithmetic makes the sequence independent of library distributions.
inline std::uint64_t Next(std::uint64_t& state) {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t value = state;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

inline std::vector<Row> Generate(std::size_t count, EDensity density, unsigned mix, std::uint64_t seed = DEFAULT_SEED) {
    if (mix != 2 && mix != 4 && mix != 8) {
        throw std::invalid_argument("Unsupported ECS workload component mix");
    }
    std::vector<Row> rows(count);
    for (Row& row: rows) {
        row.Enabled = Next(seed) % 4 != 0;
        for (unsigned index = 0; index < mix; ++index) {
            row.Values[index] = Next(seed) % 1024;
            const bool isPresent = Next(seed) % 4 == 0;
            if (density == EDensity::DENSE || (density == EDensity::SPARSE && isPresent)) {
                row.Mask |= static_cast<std::uint8_t>(1U << index);
            }
        }
    }
    return rows;
}

template<std::size_t Index>
void AddIfPresent(NEcs::World& world, NEcs::Entity entity, const Row& row) {
    if ((row.Mask & (1U << Index)) != 0) {
        world.AddComponent<Component<Index>>(entity, row.Values[Index]);
    }
}

// Setup is deliberately separate from measured operations. Empty means live entities without components.
inline std::vector<NEcs::Entity> Populate(NEcs::World& world, const std::vector<Row>& rows) {
    std::vector<NEcs::Entity> entities;
    entities.reserve(rows.size());
    for (const Row& row: rows) {
        const NEcs::Entity entity = world.CreateEntity();
        entities.push_back(entity);
        AddIfPresent<0>(world, entity, row);
        AddIfPresent<1>(world, entity, row);
        AddIfPresent<2>(world, entity, row);
        AddIfPresent<3>(world, entity, row);
        AddIfPresent<4>(world, entity, row);
        AddIfPresent<5>(world, entity, row);
        AddIfPresent<6>(world, entity, row);
        AddIfPresent<7>(world, entity, row);
        if (!row.Enabled) {
            world.QueueSetEnabled(world.GetEntityReference(entity), false);
        }
    }
    world.CommitPending();
    return entities;
}

struct Reference {
    std::uint64_t Count = 0;
    std::uint64_t Sum = 0;
    std::uint64_t Delta = 0;
};

inline Reference Expected(const std::vector<Row>& rows, unsigned index) {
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

template<unsigned Index>
class MixedSystem {
public:
    using Access =
            NEcs::NSystem::Access<NEcs::NSystem::Write<Component<Index>>, NEcs::NSystem::Read<Component<Index + 1>>>;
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

// Each phase changes one component per entity and commits on the owner thread.
inline void
Churn(NEcs::World& world, const std::vector<NEcs::Entity>& entities, const std::vector<Row>& rows, bool reverse) {
    for (std::size_t index = 0; index < entities.size(); ++index) {
        const auto entity = world.GetEntityReference(entities[index]);
        const bool present = (rows[index].Mask & 1U) != 0;
        if (present != reverse) {
            world.QueueRemoveComponent<Component<0>>(entity);
        } else {
            world.QueueAddComponent<Component<0>>(entity, rows[index].Values[0]);
        }
    }
    world.CommitPending();
}

inline void ToggleEnabled(NEcs::World& world,
                          const std::vector<NEcs::Entity>& entities,
                          const std::vector<Row>& rows,
                          bool reverse) {
    for (std::size_t index = 0; index < entities.size(); ++index) {
        const auto entity = world.GetEntityReference(entities[index]);
        world.QueueSetEnabled(entity, rows[index].Enabled == reverse);
        if ((rows[index].Mask & 1U) != 0) {
            world.QueueSetComponentEnabled<Component<0>>(entity, reverse);
        }
    }
    world.CommitPending();
}

inline void BuildHierarchy(NEcs::World& world, const std::vector<NEcs::Entity>& entities) {
    for (std::size_t index = entities.size(); index > 1; --index) {
        const std::size_t child = index - 1;
        world.QueueReparent(world.GetEntityReference(entities[child]),
                            world.GetEntityReference(entities[(child - 1) / 4]));
    }
    world.CommitPending();
}

} // namespace NEcsWorkload

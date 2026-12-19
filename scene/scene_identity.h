#pragma once

#include <compare>
#include <cstdint>
#include <optional>

#include <GraphicsEngine/ecs/hierarchy.h>

namespace NScene {

struct SceneId {
    std::uint64_t High = 0;
    std::uint64_t Low = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        return High != 0 || Low != 0;
    }

    [[nodiscard]] friend constexpr auto operator<=>(const SceneId&, const SceneId&) noexcept = default;
};

struct PersistentObjectId {
    std::uint64_t High = 0;
    std::uint64_t Low = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        return High != 0 || Low != 0;
    }

    [[nodiscard]] friend constexpr auto operator<=>(const PersistentObjectId&,
                                                    const PersistentObjectId&) noexcept = default;
};

// Section and runtime Entity generations are deliberately not part of this serialized identity.
struct SceneObjectId {
    SceneId Scene;
    PersistentObjectId Object;

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        return Scene.IsValid() && Object.IsValid();
    }

    [[nodiscard]] friend constexpr auto operator<=>(const SceneObjectId&, const SceneObjectId&) noexcept = default;
};

enum class EObjectResolveStatus {
    PENDING,
    LOADED,
    UNLOADED,
    MISSING,
};

struct ObjectResolution {
    EObjectResolveStatus Status = EObjectResolveStatus::MISSING;
    // Only LOADED exposes an ephemeral World-qualified identity; never serialize it.
    std::optional<NEcs::EntityReference> Entity;
};

} // namespace NScene

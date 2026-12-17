#pragma once

#include "GraphicsEngine/assets/asset_ref.h"
#include "GraphicsEngine/assets/dependency_graph.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <GraphicsEngine/resources/resource_identity.h>

namespace NAssets {

inline constexpr std::size_t MAX_MANIFEST_BYTES = 16 * 1024 * 1024;
inline constexpr std::size_t MAX_MANIFEST_RECORDS = 65536;
inline constexpr std::size_t MAX_MANIFEST_ARTIFACTS = 65536;
inline constexpr std::size_t MAX_MANIFEST_VARIANTS = 65536;
inline constexpr std::size_t MAX_MANIFEST_PROFILES_PER_RECORD = 64;

enum class EManifestError {
    INVALID_FORMAT,
    UNSUPPORTED_VERSION,
    INTEGRITY_FAILURE,
    LIMIT_EXCEEDED,
    INVALID_MAPPING,
    DUPLICATE_MAPPING,
    MISSING_ARTIFACT,
    MISSING_VARIANT,
    MISSING_ASSET,
    MISSING_SUBASSET,
    TYPE_MISMATCH,
    PROFILE_MISMATCH,
    MISSING_HARD_DEPENDENCY,
    HARD_CYCLE,
};

struct ManifestDiagnostic final {
    EManifestError Code;
    AssetId Id;
    std::string Detail;
};

struct ManifestArtifact final {
    // Lowercase SHA-256 content key and a stable variant token. Payload ownership is external.
    std::string Key;
    std::string Variant;

    [[nodiscard]] friend bool operator==(const ManifestArtifact&, const ManifestArtifact&) = default;
};

struct ManifestVariant final {
    std::string Profile;
    ManifestArtifact Artifact;

    [[nodiscard]] friend bool operator==(const ManifestVariant&, const ManifestVariant&) = default;
};

struct ManifestDependency final {
    AssetId Id;
    std::optional<std::string> SubassetKey;
    std::string Type;
    EDependencyPolicy Policy = EDependencyPolicy::HARD;

    [[nodiscard]] friend bool operator==(const ManifestDependency&, const ManifestDependency&) = default;
};

struct ManifestRecord final {
    AssetId Id;
    std::optional<std::string> SubassetKey;
    std::string Type;
    std::vector<ManifestVariant> Variants;
    std::vector<ManifestDependency> Dependencies;

    [[nodiscard]] friend bool operator==(const ManifestRecord&, const ManifestRecord&) = default;
};

struct ResolvedAsset final {
    NResources::ResourceIdentity Identity;
    ManifestArtifact Artifact;
    std::vector<ManifestDependency> Dependencies;
};

// Immutable after construction. All views returned by Records/Artifacts require this object to stay alive.
class RuntimeManifest final {
public:
    [[nodiscard]] static std::expected<RuntimeManifest, ManifestDiagnostic>
    Build(std::span<const ManifestRecord> records, std::span<const ManifestArtifact> artifacts);
    [[nodiscard]] static std::expected<RuntimeManifest, ManifestDiagnostic> Decode(std::span<const std::byte> bytes);

    // Encodes a validated manifest in canonical v1 order; allocation failures propagate.
    [[nodiscard]] std::vector<std::byte> Encode() const;
    [[nodiscard]] const std::vector<ManifestRecord>& Records() const noexcept;
    [[nodiscard]] const std::vector<ManifestArtifact>& Artifacts() const noexcept;

    template<TaggedAsset T>
    [[nodiscard]] std::expected<ResolvedAsset, ManifestDiagnostic> Resolve(const AssetRef<T>& ref,
                                                                           std::string_view profile) const {
        return ResolveTyped(ref.Id, ref.SubassetKey, AssetTypeTag<T>::Value, profile);
    }

    [[nodiscard]] std::expected<ResolvedAsset, ManifestDiagnostic>
    ResolveTyped(AssetId id,
                 const std::optional<std::string>& subassetKey,
                 std::string_view type,
                 std::string_view profile) const;

private:
    std::vector<ManifestRecord> m_records;
    std::vector<ManifestArtifact> m_artifacts;
};

// Readers retain a complete generation. A rejected candidate leaves the old generation visible.
class RuntimeManifestStore final {
public:
    [[nodiscard]] std::shared_ptr<const RuntimeManifest> Snapshot() const;
    [[nodiscard]] std::expected<void, ManifestDiagnostic> Publish(std::span<const std::byte> bytes);

private:
    mutable std::mutex m_mutex;
    std::shared_ptr<const RuntimeManifest> m_snapshot;
};

} // namespace NAssets

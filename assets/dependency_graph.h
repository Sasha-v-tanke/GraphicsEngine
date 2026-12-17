#pragma once

#include "GraphicsEngine/assets/asset_registry.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace NAssets {

inline constexpr std::size_t MAX_DEPENDENCY_EDGES = 65536;

enum class EDependencyPolicy {
    HARD,
    SOFT,
    OPTIONAL,
};

enum class EDependencyOrigin {
    IMPORTER,
    METADATA,
};

struct DependencyEdge final {
    AssetId Source;
    AssetId Target;
    std::optional<std::string> SubassetKey;
    std::string Type;
    std::uint32_t SchemaVersion = 0;
    EDependencyPolicy Policy = EDependencyPolicy::HARD;
    EDependencyOrigin Origin = EDependencyOrigin::IMPORTER;
    std::string Provenance;

    [[nodiscard]] friend bool operator==(const DependencyEdge&, const DependencyEdge&) = default;
};

enum class EDependencyError {
    INVALID_EDGE,
    MISSING_SOURCE,
    MISSING_HARD,
    MISSING_SOFT,
    MISSING_OPTIONAL,
    TYPE_MISMATCH,
    SCHEMA_MISMATCH,
    HARD_CYCLE,
    LIMIT_EXCEEDED,
};

struct DependencyDiagnostic final {
    EDependencyError Code;
    AssetId Source;
    AssetId Target;
    std::string Provenance;

    [[nodiscard]] friend bool operator==(const DependencyDiagnostic&, const DependencyDiagnostic&) = default;
};

class DependencySnapshot final {
public:
    [[nodiscard]] std::shared_ptr<const RegistrySnapshot> Registry() const noexcept;
    [[nodiscard]] const std::vector<DependencyEdge>& Edges() const noexcept;
    [[nodiscard]] const std::vector<DependencyDiagnostic>& Unresolved() const noexcept;
    // Hard dependencies precede their consumers. Each registry AssetId occurs once.
    [[nodiscard]] const std::vector<AssetId>& TopologicalOrder() const noexcept;

private:
    friend class DependencyGraph;

    std::shared_ptr<const RegistrySnapshot> m_registry;
    std::vector<DependencyEdge> m_edges;
    std::vector<DependencyDiagnostic> m_unresolved;
    std::vector<AssetId> m_order;
};

class DependencyGraph final {
public:
    [[nodiscard]] std::shared_ptr<const DependencySnapshot> Snapshot() const;

    // The importer supplies the complete edge table and changed source IDs after registry publication.
    // Include added and removed AssetIds, even if they have no edges or are absent from the new registry.
    // Also include content/metadata changes that leave the edge table unchanged.
    // A failed update preserves the old graph; readers retain its registry and graph for their lifetime.
    // Concurrent readers are safe. Writers are serialized; a caller must not reenter Update.
    [[nodiscard]] std::expected<std::vector<AssetId>, std::vector<DependencyDiagnostic>>
    Update(std::shared_ptr<const RegistrySnapshot> registry,
           std::span<const DependencyEdge> edges,
           std::span<const AssetId> changedSources = {});

private:
    mutable std::mutex m_mutex;
    std::shared_ptr<const DependencySnapshot> m_snapshot;
};

} // namespace NAssets

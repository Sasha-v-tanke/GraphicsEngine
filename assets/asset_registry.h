#pragma once

#include "GraphicsEngine/assets/asset_meta.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace NAssets {

inline constexpr std::size_t MAX_REGISTRY_SOURCES = 4096;
inline constexpr std::size_t MAX_REGISTRY_SCAN_ENTRIES = 16384;

enum class ERegistryError {
    INVALID_ROOT,
    INVALID_SOURCE,
    INVALID_METADATA,
    INVALID_TYPE,
    DUPLICATE_ID,
    DUPLICATE_LOCATOR,
    LIMIT_EXCEEDED,
    CASE_COLLISION,
    ORPHAN_METADATA,
};

struct RegistryDiagnostic final {
    ERegistryError Code;
    std::string Locator;
    std::string Detail;

    [[nodiscard]] friend bool operator==(const RegistryDiagnostic&, const RegistryDiagnostic&) = default;
};

struct RegistrySource final {
    std::filesystem::path Locator;
    std::string Type;
};

struct RegistryRecord final {
    AssetId Id;
    std::string Locator;
    std::string Type;
    std::string Importer;
    std::uint32_t SchemaVersion = 0;
    std::map<std::string, std::string, std::less<>> Settings;

    [[nodiscard]] friend bool operator==(const RegistryRecord&, const RegistryRecord&) = default;
};

struct AssetMount final {
    std::string Name;
    std::filesystem::path Directory;
};

enum class EAssetChange {
    ADDED,
    REMOVED,
    MOVED,
    MODIFIED,
};

struct AssetChange final {
    EAssetChange Kind;
    AssetId Id;
    std::string Locator;
    std::string PreviousLocator;

    [[nodiscard]] friend bool operator==(const AssetChange&, const AssetChange&) = default;
};

struct AssetDiscoveryReport final {
    std::vector<AssetChange> Changes;
    std::vector<RegistryDiagnostic> Orphans;
};

struct AssetDiscoveryLimits final {
    std::uint64_t MaxFileBytes = 256ULL * 1024 * 1024;
    std::uint64_t MaxTotalBytes = 1024ULL * 1024 * 1024;
};

// The resolver supplies the logical type for each validated source and sidecar.
using AssetTypeResolver = std::function<std::string(std::string_view locator, const AssetMeta& meta)>;

[[nodiscard]] std::expected<std::string, RegistryDiagnostic> MakeAssetLocator(std::string_view mount,
                                                                              std::string_view relative);

class RegistrySnapshot final {
public:
    [[nodiscard]] std::uint64_t Version() const noexcept;
    // Returned pointers are borrowed: retain the owning snapshot while using them.
    [[nodiscard]] const RegistryRecord* Find(AssetId id) const noexcept;
    [[nodiscard]] const RegistryRecord* Find(std::string_view locator) const noexcept;
    [[nodiscard]] std::expected<const RegistryRecord*, RegistryDiagnostic> FindTyped(AssetId id,
                                                                                     std::string_view type) const;
    [[nodiscard]] const std::map<AssetId, RegistryRecord>& Records() const noexcept;

private:
    friend class AssetRegistry;

    std::uint64_t m_version = 0;
    std::map<AssetId, RegistryRecord> m_records;
    std::map<std::string, AssetId, std::less<>> m_locators;
    std::map<AssetId, std::array<std::uint32_t, 8>> m_sourceFingerprints;
};

class AssetRegistry final {
public:
    AssetRegistry();
    [[nodiscard]] std::shared_ptr<const RegistrySnapshot> Snapshot() const;
    // sources is the complete set of authoring sources, not a filesystem discovery request.
    [[nodiscard]] std::expected<void, std::vector<RegistryDiagnostic>>
    Refresh(const std::filesystem::path& root, const std::vector<RegistrySource>& sources);

    // Scans a complete, quiescent set of local roots. The resolver runs synchronously
    // in locator order under the writer lock and must not reenter a refresh on this registry.
    [[nodiscard]] std::expected<AssetDiscoveryReport, std::vector<RegistryDiagnostic>>
    RefreshDiscovered(std::span<const AssetMount> mounts,
                      const AssetTypeResolver& resolveType,
                      const AssetDiscoveryLimits& limits = {});

private:
    [[nodiscard]] static std::optional<RegistryDiagnostic> InsertRecord(RegistrySnapshot& snapshot,
                                                                        RegistryRecord record);
    void PublishSnapshot(std::shared_ptr<const RegistrySnapshot> next);

private:
    std::mutex m_writerMutex;
    mutable std::shared_mutex m_snapshotMutex;
    std::shared_ptr<const RegistrySnapshot> m_snapshot;
};

} // namespace NAssets

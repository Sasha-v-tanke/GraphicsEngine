#pragma once

#include "GraphicsEngine/assets/asset_meta.h"
#include "GraphicsEngine/assets/asset_ref.h"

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
#include <utility>
#include <vector>

namespace NAssets {

inline constexpr std::size_t MAX_REGISTRY_SOURCES = 4096;
inline constexpr std::size_t MAX_REGISTRY_SCAN_ENTRIES = 16384;
inline constexpr std::size_t MAX_REGISTRY_SUBASSETS = MAX_REGISTRY_SOURCES * 16;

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

struct SubassetRecord final {
    AssetId Parent;
    std::string Key;
    std::string Provenance;
    std::string Type;

    [[nodiscard]] friend bool operator==(const SubassetRecord&, const SubassetRecord&) = default;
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
    // Returned pointers are borrowed from this immutable snapshot.
    [[nodiscard]] const SubassetRecord* FindSubasset(AssetId parent, std::string_view key) const;

    template<TaggedAsset T>
    [[nodiscard]] std::expected<const RegistryRecord*, AssetRefDiagnostic> Resolve(const AssetRef<T>& ref) const {
        const RegistryRecord* parent = Find(ref.Id);
        if (parent == nullptr) {
            return std::unexpected(AssetRefDiagnostic{EAssetRefError::MISSING_ASSET, ref.Id, {}, "unknown AssetId"});
        }
        const std::string_view tag = AssetTypeTag<T>::Value;
        if (!IsValidAssetRefToken(tag)) {
            return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_TAG, ref.Id, {}, "invalid type tag"});
        }
        if (!ref.SubassetKey) {
            if (parent->Type != tag) {
                return std::unexpected(
                        AssetRefDiagnostic{EAssetRefError::TYPE_MISMATCH, ref.Id, {}, "asset type mismatch"});
            }
            return parent;
        }
        if (!IsValidAssetRefToken(*ref.SubassetKey)) {
            return std::unexpected(
                    AssetRefDiagnostic{EAssetRefError::INVALID_KEY, ref.Id, *ref.SubassetKey, "invalid subasset key"});
        }
        const SubassetRecord* subasset = FindSubasset(ref.Id, *ref.SubassetKey);
        if (subasset == nullptr) {
            return std::unexpected(
                    AssetRefDiagnostic{EAssetRefError::MISSING_SUBASSET, ref.Id, *ref.SubassetKey, "unknown subasset"});
        }
        if (subasset->Type != tag) {
            return std::unexpected(AssetRefDiagnostic{EAssetRefError::TYPE_MISMATCH,
                                                      ref.Id,
                                                      *ref.SubassetKey,
                                                      "subasset type mismatch"});
        }
        return parent;
    }

private:
    friend class AssetRegistry;

    std::uint64_t m_version = 0;
    std::map<AssetId, RegistryRecord> m_records;
    std::map<std::string, AssetId, std::less<>> m_locators;
    std::map<AssetId, std::array<std::uint32_t, 8>> m_sourceFingerprints;
    std::map<std::pair<AssetId, std::string>, SubassetRecord> m_subassets;
    // Reservations survive removal and invalidation for this registry's lifetime.
    std::map<std::pair<AssetId, std::string>, SubassetRecord> m_subassetHistory;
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

    // Replaces the complete subasset table atomically. Keys and provenance are importer-owned stable names.
    [[nodiscard]] std::expected<void, std::vector<AssetRefDiagnostic>>
    PublishSubassets(std::span<const SubassetRecord> subassets);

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

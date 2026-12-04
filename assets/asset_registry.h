#pragma once

#include "GraphicsEngine/assets/asset_meta.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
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
};

class AssetRegistry final {
public:
    AssetRegistry();
    [[nodiscard]] std::shared_ptr<const RegistrySnapshot> Snapshot() const;
    // sources is the complete set of authoring sources, not a filesystem discovery request.
    [[nodiscard]] std::expected<void, std::vector<RegistryDiagnostic>>
    Refresh(const std::filesystem::path& root, const std::vector<RegistrySource>& sources);

private:
    std::mutex m_writerMutex;
    mutable std::shared_mutex m_snapshotMutex;
    std::shared_ptr<const RegistrySnapshot> m_snapshot;
};

} // namespace NAssets

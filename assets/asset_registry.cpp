#include "asset_registry.h"
#include "source_fingerprint.h"

#include <algorithm>
#include <limits>
#include <set>
#include <tuple>
#include <utility>

#include <assets/asset_names.h>

namespace NAssets {
#ifdef GRAPHICS_ENGINE_ASSETS_FAULT_INJECTION
namespace NDetail {
void RegistryBuildFaultHook();
}
#endif
namespace {

struct SidecarNameCache final {
    std::size_t EntryCount = 0;
    std::map<std::filesystem::path, std::set<std::string, std::less<>>> Names;
};

[[nodiscard]] std::expected<bool, RegistryDiagnostic>
HasExactSidecarName(SidecarNameCache& cache, const std::filesystem::path& sidecar, const std::string& supplied) {
    const auto parent = sidecar.parent_path();
    auto found = cache.Names.find(parent);
    if (found == cache.Names.end()) {
        std::set<std::string, std::less<>> names;
        for (const auto& entry: std::filesystem::directory_iterator(parent)) {
            if (cache.EntryCount == MAX_REGISTRY_SCAN_ENTRIES)
                return std::unexpected(RegistryDiagnostic{ERegistryError::LIMIT_EXCEEDED,
                                                          supplied,
                                                          "sidecar directory scan limit exceeded"});
            ++cache.EntryCount;
            names.insert(entry.path().filename().string());
        }
        found = cache.Names.emplace(parent, std::move(names)).first;
    }
    return found->second.contains(sidecar.filename().string());
}

[[nodiscard]] bool IsValidType(std::string_view value) {
    return !value.empty() && value.find_first_of("\r\n") == std::string_view::npos;
}

[[nodiscard]] std::expected<std::string, RegistryDiagnostic>
ResolveLocator(const std::filesystem::path& root, const std::filesystem::path& locator, SidecarNameCache& cache) {
    const std::string supplied = locator.generic_string();
    if (locator.empty() || locator.is_absolute() || supplied.empty() || supplied.find('\0') != std::string::npos)
        return std::unexpected(
                RegistryDiagnostic{ERegistryError::INVALID_SOURCE, supplied, "expected relative locator"});
    for (const auto& component: locator) {
        if (component == "..")
            return std::unexpected(
                    RegistryDiagnostic{ERegistryError::INVALID_SOURCE, supplied, "locator escapes root"});
    }
    const auto normalized = locator.lexically_normal();
    if (normalized.empty() || normalized == ".")
        return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_SOURCE, supplied, "empty locator"});
    auto path = root;
    for (const auto& component: normalized) {
        path /= component;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
            return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_SOURCE, supplied, "symlink source"});
    }
    if (!std::filesystem::is_regular_file(path) || std::filesystem::hard_link_count(path) != 1)
        return std::unexpected(
                RegistryDiagnostic{ERegistryError::INVALID_SOURCE, supplied, "missing or aliased source"});
    if (!NDetail::IsRegistrySourceName(path.filename().string()))
        return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_SOURCE, supplied, "reserved source name"});
    const auto sidecar = MetaPathFor(path);
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(sidecar)) ||
        !std::filesystem::is_regular_file(sidecar) || std::filesystem::hard_link_count(sidecar) != 1)
        return std::unexpected(
                RegistryDiagnostic{ERegistryError::INVALID_METADATA, supplied, "missing or aliased metadata"});
    const auto exactSidecarName = HasExactSidecarName(cache, sidecar, supplied);
    if (!exactSidecarName)
        return std::unexpected(exactSidecarName.error());
    if (!*exactSidecarName)
        return std::unexpected(
                RegistryDiagnostic{ERegistryError::INVALID_METADATA, supplied, "noncanonical metadata filename"});
    return normalized.generic_string();
}

} // namespace

std::uint64_t RegistrySnapshot::Version() const noexcept {
    return m_version;
}

const RegistryRecord* RegistrySnapshot::Find(AssetId id) const noexcept {
    const auto found = m_records.find(id);
    return found == m_records.end() ? nullptr : &found->second;
}

const RegistryRecord* RegistrySnapshot::Find(std::string_view locator) const noexcept {
    const auto found = m_locators.find(locator);
    return found == m_locators.end() ? nullptr : Find(found->second);
}

std::expected<const RegistryRecord*, RegistryDiagnostic> RegistrySnapshot::FindTyped(AssetId id,
                                                                                     std::string_view type) const {
    const auto* record = Find(id);
    if (record == nullptr)
        return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_SOURCE, "", "unknown AssetId"});
    if (record->Type != type)
        return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_TYPE, record->Locator, "type mismatch"});
    return record;
}

const std::map<AssetId, RegistryRecord>& RegistrySnapshot::Records() const noexcept {
    return m_records;
}

const SubassetRecord* RegistrySnapshot::FindSubasset(AssetId parent, std::string_view key) const {
    const auto found = m_subassets.find({parent, std::string(key)});
    return found == m_subassets.end() ? nullptr : &found->second;
}

AssetRegistry::AssetRegistry()
    : m_snapshot(std::make_shared<const RegistrySnapshot>()) {
}

std::shared_ptr<const RegistrySnapshot> AssetRegistry::Snapshot() const {
    std::shared_lock snapshotLock(m_snapshotMutex);
    return m_snapshot;
}

std::optional<RegistryDiagnostic> AssetRegistry::InsertRecord(RegistrySnapshot& snapshot, RegistryRecord record) {
    const auto [locatorIterator, locatorInserted] = snapshot.m_locators.emplace(record.Locator, record.Id);
    if (!locatorInserted)
        return RegistryDiagnostic{ERegistryError::DUPLICATE_LOCATOR, record.Locator, "duplicate source locator"};

    const AssetId id = record.Id;
    const auto [recordIterator, idInserted] = snapshot.m_records.emplace(id, std::move(record));
    if (!idInserted)
        return RegistryDiagnostic{ERegistryError::DUPLICATE_ID,
                                  locatorIterator->first,
                                  "duplicate AssetId " + id.ToString() + " at " + recordIterator->second.Locator};
    return std::nullopt;
}

void AssetRegistry::PublishSnapshot(std::shared_ptr<const RegistrySnapshot> next) {
    std::unique_lock snapshotLock(m_snapshotMutex);
    m_snapshot = std::move(next);
}

std::expected<void, std::vector<RegistryDiagnostic>>
AssetRegistry::Refresh(const std::filesystem::path& suppliedRoot, const std::vector<RegistrySource>& sources) {
    std::lock_guard writerLock(m_writerMutex);
    std::vector<RegistryDiagnostic> diagnostics;
    if (sources.size() > MAX_REGISTRY_SOURCES) {
        diagnostics.push_back({ERegistryError::LIMIT_EXCEEDED, "", "too many sources"});
        return std::unexpected(std::move(diagnostics));
    }
    std::filesystem::path root;
    try {
        root = std::filesystem::canonical(suppliedRoot);
        if (!std::filesystem::is_directory(root)) {
            diagnostics.push_back({ERegistryError::INVALID_ROOT, "", "root is not a directory"});
            return std::unexpected(std::move(diagnostics));
        }
    } catch (const std::filesystem::filesystem_error& error) {
        diagnostics.push_back({ERegistryError::INVALID_ROOT, "", error.code().message()});
        return std::unexpected(std::move(diagnostics));
    }
    auto next = std::make_shared<RegistrySnapshot>();
    const auto previous = Snapshot();
    if (previous->Version() == std::numeric_limits<std::uint64_t>::max()) {
        diagnostics.push_back({ERegistryError::LIMIT_EXCEEDED, "", "registry version exhausted"});
        return std::unexpected(std::move(diagnostics));
    }
    next->m_version = previous->Version() + 1;
    std::vector<const RegistrySource*> ordered;
    SidecarNameCache sidecarNames;
    ordered.reserve(sources.size());
    for (const auto& source: sources)
        ordered.push_back(&source);
    std::sort(ordered.begin(), ordered.end(), [](const auto* first, const auto* second) {
        return std::tie(first->Locator, first->Type) < std::tie(second->Locator, second->Type);
    });
    for (const auto* source: ordered) {
        const auto supplied = source->Locator.generic_string();
        try {
            if (!IsValidType(source->Type)) {
                diagnostics.push_back({ERegistryError::INVALID_TYPE, supplied, "empty or multiline type"});
                continue;
            }
            const auto locator = ResolveLocator(root, source->Locator, sidecarNames);
            if (!locator) {
                if (locator.error().Code == ERegistryError::LIMIT_EXCEEDED)
                    return std::unexpected(std::vector{locator.error()});
                diagnostics.push_back(locator.error());
                continue;
            }
            const auto meta = ReadMeta(root / *locator);
            if (!meta) {
                diagnostics.push_back({ERegistryError::INVALID_METADATA, *locator, meta.error()});
                continue;
            }
            RegistryRecord record{.Id = meta->Id,
                                  .Locator = *locator,
                                  .Type = source->Type,
                                  .Importer = meta->Importer,
                                  .SchemaVersion = meta->SchemaVersion,
                                  .Settings = meta->Settings};
            std::error_code sizeError;
            const auto sourceSize = std::filesystem::file_size(root / *locator, sizeError);
            if (!sizeError && sourceSize <= AssetDiscoveryLimits{}.MaxFileBytes &&
                sourceSize <= NDetail::MAX_FINGERPRINT_BYTES) {
                const auto fingerprint = NDetail::FingerprintSource(root / *locator, sourceSize);
                if (fingerprint)
                    next->m_sourceFingerprints.emplace(record.Id, *fingerprint);
            }
            if (const auto diagnostic = InsertRecord(*next, std::move(record))) {
                diagnostics.push_back(*diagnostic);
                if (diagnostic->Code == ERegistryError::DUPLICATE_LOCATOR)
                    continue;
            }
#ifdef GRAPHICS_ENGINE_ASSETS_FAULT_INJECTION
            NDetail::RegistryBuildFaultHook();
#endif
        } catch (const std::filesystem::filesystem_error& error) {
            diagnostics.push_back({ERegistryError::INVALID_SOURCE, supplied, error.code().message()});
        }
    }
    if (!diagnostics.empty()) {
        std::sort(diagnostics.begin(), diagnostics.end(), [](const auto& first, const auto& second) {
            return std::tie(first.Locator, first.Code, first.Detail) <
                   std::tie(second.Locator, second.Code, second.Detail);
        });
        return std::unexpected(std::move(diagnostics));
    }
    next->m_subassetHistory = previous->m_subassetHistory;
    for (const auto& [identity, subasset]: previous->m_subassets) {
        const RegistryRecord* old = previous->Find(identity.first);
        const RegistryRecord* current = next->Find(identity.first);
        const auto oldFingerprint = previous->m_sourceFingerprints.find(identity.first);
        const auto currentFingerprint = next->m_sourceFingerprints.find(identity.first);
        if (old != nullptr && current != nullptr && old->Type == current->Type && old->Importer == current->Importer &&
            old->SchemaVersion == current->SchemaVersion && old->Settings == current->Settings &&
            oldFingerprint != previous->m_sourceFingerprints.end() &&
            currentFingerprint != next->m_sourceFingerprints.end() &&
            oldFingerprint->second == currentFingerprint->second) {
            next->m_subassets.emplace(identity, subasset);
        }
    }
    PublishSnapshot(std::move(next));
    return {};
}

std::expected<void, std::vector<AssetRefDiagnostic>>
AssetRegistry::PublishSubassets(std::span<const SubassetRecord> subassets) {
    std::lock_guard writerLock(m_writerMutex);
    const std::shared_ptr<const RegistrySnapshot> previous = Snapshot();
    if (subassets.size() > MAX_REGISTRY_SUBASSETS) {
        return std::unexpected(
                std::vector{AssetRefDiagnostic{EAssetRefError::LIMIT_EXCEEDED, {}, {}, "too many subassets"}});
    }
    if (previous->Version() == std::numeric_limits<std::uint64_t>::max()) {
        return std::unexpected(
                std::vector{AssetRefDiagnostic{EAssetRefError::LIMIT_EXCEEDED, {}, {}, "registry version exhausted"}});
    }
    // Validate borrowed fields before copying them into staging storage or diagnostics.
    for (const SubassetRecord& subasset: subassets) {
        if (!IsValidAssetRefToken(subasset.Key) || !IsValidAssetRefToken(subasset.Provenance)) {
            return std::unexpected(std::vector{
                    AssetRefDiagnostic{EAssetRefError::INVALID_KEY, subasset.Parent, {}, "invalid key or provenance"}});
        }
        if (!IsValidAssetRefToken(subasset.Type)) {
            return std::unexpected(std::vector{
                    AssetRefDiagnostic{EAssetRefError::INVALID_TAG, subasset.Parent, {}, "invalid type tag"}});
        }
    }
    auto next = std::make_shared<RegistrySnapshot>(*previous);
    next->m_subassets.clear();
    std::vector<AssetRefDiagnostic> diagnostics;
    std::set<std::pair<AssetId, std::string>> provenance;
    std::map<std::pair<AssetId, std::string>, std::string> previousKeys;
    for (const auto& [identity, subasset]: previous->m_subassetHistory) {
        previousKeys.emplace(std::pair{subasset.Parent, subasset.Provenance}, subasset.Key);
    }
    std::vector<SubassetRecord> ordered(subassets.begin(), subassets.end());
    std::sort(ordered.begin(), ordered.end(), [](const SubassetRecord& first, const SubassetRecord& second) {
        return std::tie(first.Parent, first.Key, first.Provenance, first.Type) <
               std::tie(second.Parent, second.Key, second.Provenance, second.Type);
    });
    for (const SubassetRecord& subasset: ordered) {
        const auto priorKey = previous->m_subassetHistory.find({subasset.Parent, subasset.Key});
        const auto priorProvenance = previousKeys.find({subasset.Parent, subasset.Provenance});
        if (previous->Find(subasset.Parent) == nullptr) {
            diagnostics.push_back({EAssetRefError::MISSING_ASSET, subasset.Parent, subasset.Key, "unknown parent"});
        } else if (priorKey != previous->m_subassetHistory.end() &&
                   priorKey->second.Provenance != subasset.Provenance) {
            diagnostics.push_back({EAssetRefError::AMBIGUOUS_PROVENANCE,
                                   subasset.Parent,
                                   subasset.Key,
                                   "stable key belongs to another provenance"});
        } else if (priorProvenance != previousKeys.end() && priorProvenance->second != subasset.Key) {
            diagnostics.push_back({EAssetRefError::AMBIGUOUS_PROVENANCE,
                                   subasset.Parent,
                                   subasset.Key,
                                   "provenance changed stable key"});
        } else if (priorKey != previous->m_subassetHistory.end() && priorKey->second.Type != subasset.Type) {
            diagnostics.push_back(
                    {EAssetRefError::TYPE_MISMATCH, subasset.Parent, subasset.Key, "stable subasset type changed"});
        } else if (!provenance.emplace(subasset.Parent, subasset.Provenance).second) {
            diagnostics.push_back({EAssetRefError::AMBIGUOUS_PROVENANCE,
                                   subasset.Parent,
                                   subasset.Key,
                                   "duplicate provenance within parent"});
        } else if (!next->m_subassets.emplace(std::pair{subasset.Parent, subasset.Key}, subasset).second) {
            diagnostics.push_back({EAssetRefError::DUPLICATE_SUBASSET,
                                   subasset.Parent,
                                   subasset.Key,
                                   "duplicate subasset key within parent"});
        } else if (!next->m_subassetHistory.contains({subasset.Parent, subasset.Key})) {
            if (next->m_subassetHistory.size() == MAX_REGISTRY_SUBASSETS) {
                diagnostics.push_back({EAssetRefError::LIMIT_EXCEEDED,
                                       subasset.Parent,
                                       subasset.Key,
                                       "subasset history limit exceeded"});
            } else {
                next->m_subassetHistory.emplace(std::pair{subasset.Parent, subasset.Key}, subasset);
            }
        }
    }
    if (!diagnostics.empty()) {
        return std::unexpected(std::move(diagnostics));
    }
    next->m_version = previous->Version() + 1;
    PublishSnapshot(std::move(next));
    return {};
}

} // namespace NAssets

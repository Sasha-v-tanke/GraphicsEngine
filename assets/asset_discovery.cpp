#include "asset_names.h"
#include "asset_registry.h"
#include "source_fingerprint.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <limits>
#include <system_error>
#include <tuple>
#include <utility>

namespace NAssets {
namespace {

constexpr std::size_t MAX_MOUNTS = 64;
constexpr std::size_t MAX_RELATIVE_BYTES = 4096;
constexpr std::size_t MAX_MOUNT_NAME_BYTES = 64;

struct FoldRange final {
    char32_t First;
    char32_t Last;
    unsigned Stride;
    int Delta;
};

struct FoldExpansion final {
    char32_t CodePoint;
    std::u32string_view Replacement;
};

#include "unicode_case_folding.inc"

struct MountedRoot final {
    std::string Name;
    std::filesystem::path Directory;
};

struct DiscoveredSource final {
    std::string Locator;
    AssetMeta Metadata;
    NDetail::SourceFingerprint Fingerprint{};
};

struct ScanResult final {
    std::vector<RegistryDiagnostic> Errors;
    std::vector<RegistryDiagnostic> Orphans;
    std::vector<DiscoveredSource> Sources;
    std::map<AssetId, std::string> Identities;
    std::size_t Entries = 0;
    std::uintmax_t MetaBytes = 0;
    std::uint64_t SourceBytes = 0;
};

using FilesByPath = std::map<std::string, std::filesystem::path, std::less<>>;

bool IsAsciiAlphanumeric(char character) {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9');
}

bool IsValidMountName(std::string_view name) {
    return !name.empty() && name.size() <= MAX_MOUNT_NAME_BYTES && IsAsciiAlphanumeric(name.front()) &&
           std::ranges::all_of(name, [](char character) {
               return IsAsciiAlphanumeric(character) || character == '-' || character == '_';
           });
}

std::optional<std::u32string> DecodeUtf8(std::string_view text) {
    std::u32string codePoints;
    for (std::size_t index = 0; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index++]);
        if (first <= 0x7F) {
            codePoints.push_back(first);
            continue;
        }
        if (first < 0xC2 || first > 0xF4) {
            return std::nullopt;
        }
        const unsigned count = first < 0xE0 ? 1U : (first < 0xF0 ? 2U : 3U);
        if (count > text.size() - index) {
            return std::nullopt;
        }
        char32_t point = first & (0x7FU >> (count + 1));
        for (unsigned offset = 0; offset < count; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index++]);
            if ((byte & 0xC0U) != 0x80U) {
                return std::nullopt;
            }
            point = (point << 6U) | (byte & 0x3FU);
        }
        if ((count == 2 && point < 0x800) || (count == 3 && point < 0x10000) || (point >= 0xD800 && point <= 0xDFFF) ||
            point > 0x10FFFF) {
            return std::nullopt;
        }
        codePoints.push_back(point);
    }
    return codePoints;
}

std::u32string FoldCase(std::u32string_view name) {
    std::u32string folded;
    for (char32_t point: name) {
        auto range = std::ranges::upper_bound(FOLD_RANGES, point, {}, &FoldRange::First);
        if (range != std::begin(FOLD_RANGES)) {
            --range;
            if (point <= range->Last && (point - range->First) % range->Stride == 0) {
                folded.push_back(static_cast<char32_t>(static_cast<int>(point) + range->Delta));
                continue;
            }
        }
        const auto expansion = std::ranges::lower_bound(FOLD_EXPANSIONS, point, {}, &FoldExpansion::CodePoint);
        if (expansion != std::end(FOLD_EXPANSIONS) && expansion->CodePoint == point) {
            folded.append(expansion->Replacement);
        } else {
            folded.push_back(point);
        }
    }
    return folded;
}

bool IsValidComponent(std::string_view name) {
    return !name.empty() && name != "." && name != ".." && std::ranges::none_of(name, [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x20 || byte == 0x7F || character == '\\' || character == ':';
    });
}

std::string JoinLocator(std::string_view mount, std::string_view relative) {
    std::string locator(mount);
    locator += ':';
    locator += relative;
    return locator;
}

std::string Utf8Name(const std::filesystem::path& path) {
    const std::u8string name = path.filename().u8string();
    return {name.begin(), name.end()};
}

bool ContainsPath(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    if (std::ranges::mismatch(root, candidate).in1 == root.end()) {
        return true;
    }
    // Canonical paths may retain a caller's spelling on a case-insensitive filesystem.
    const auto rootDepth = std::ranges::distance(root);
    auto depth = std::ranges::distance(candidate);
    if (depth < rootDepth) {
        return false;
    }
    std::filesystem::path ancestor = candidate;
    for (; depth > rootDepth; --depth) {
        ancestor = ancestor.parent_path();
    }
    return std::filesystem::equivalent(root, ancestor);
}

std::vector<MountedRoot> ResolveMounts(std::span<const AssetMount> mounts, std::vector<RegistryDiagnostic>& errors) {
    std::vector<const AssetMount*> ordered;
    for (const AssetMount& mount: mounts) {
        if (!IsValidMountName(mount.Name)) {
            errors.push_back({ERegistryError::INVALID_ROOT, "", "invalid mount name"});
            continue;
        }
        ordered.push_back(&mount);
    }
    std::ranges::sort(ordered, {}, [](const AssetMount* mount) { return mount->Name; });

    std::map<std::u32string, std::string> names;
    for (const AssetMount* mount: ordered) {
        const auto [existing, inserted] = names.emplace(FoldCase(*DecodeUtf8(mount->Name)), mount->Name);
        if (!inserted) {
            errors.push_back(
                    {ERegistryError::CASE_COLLISION, mount->Name, "mount name conflicts with " + existing->second});
        }
    }
    if (!errors.empty()) {
        return {};
    }

    std::vector<MountedRoot> roots;
    for (const AssetMount* mount: ordered) {
        if (mount->Directory.empty() || mount->Directory.native().find(std::filesystem::path::value_type{}) !=
                                                std::filesystem::path::string_type::npos) {
            errors.push_back({ERegistryError::INVALID_ROOT, mount->Name, "invalid mount directory"});
            continue;
        }
        try {
            std::filesystem::path directory = std::filesystem::canonical(mount->Directory);
            if (!std::filesystem::is_directory(directory)) {
                errors.push_back({ERegistryError::INVALID_ROOT, mount->Name, "mount must resolve to a directory"});
                continue;
            }
            const auto overlap = std::ranges::find_if(roots, [&](const MountedRoot& root) {
                return std::filesystem::equivalent(root.Directory, directory) ||
                       ContainsPath(root.Directory, directory) || ContainsPath(directory, root.Directory);
            });
            if (overlap != roots.end()) {
                errors.push_back({ERegistryError::INVALID_ROOT, mount->Name, "mount overlaps " + overlap->Name});
                continue;
            }
            roots.push_back({mount->Name, std::move(directory)});
        } catch (const std::filesystem::filesystem_error& error) {
            errors.push_back({ERegistryError::INVALID_ROOT, mount->Name, error.code().message()});
        }
    }
    return roots;
}

bool ScanDirectory(const MountedRoot& root,
                   const std::filesystem::path& directory,
                   const std::string& parent,
                   std::size_t depth,
                   FilesByPath& files,
                   ScanResult& scan) {
    std::map<std::string, std::filesystem::path, std::less<>> children;
    try {
        for (const std::filesystem::directory_entry& entry: std::filesystem::directory_iterator(directory)) {
            if (scan.Entries == MAX_REGISTRY_SCAN_ENTRIES) {
                scan.Errors.push_back({ERegistryError::LIMIT_EXCEEDED, "", "discovery entry limit exceeded"});
                return false;
            }
            ++scan.Entries;
            children.emplace(Utf8Name(entry.path()), entry.path());
        }
    } catch (const std::filesystem::filesystem_error& error) {
        scan.Errors.push_back({ERegistryError::INVALID_SOURCE, JoinLocator(root.Name, parent), error.code().message()});
        return true;
    }

    std::map<std::u32string, std::string> names;
    for (const auto& [name, path]: children) {
        std::string relative = parent;
        if (!relative.empty()) {
            relative += '/';
        }
        relative += name;
        const std::optional<std::u32string> codePoints = DecodeUtf8(name);
        if (relative.size() > MAX_RELATIVE_BYTES || !IsValidComponent(name) || !codePoints) {
            scan.Errors.push_back(
                    {ERegistryError::INVALID_SOURCE, JoinLocator(root.Name, parent), "invalid directory entry name"});
            continue;
        }
        const std::string locator = JoinLocator(root.Name, relative);
        if (depth > MaxMetaScanDepth) {
            scan.Errors.push_back({ERegistryError::LIMIT_EXCEEDED, locator, "discovery depth limit exceeded"});
            return false;
        }
        const auto [existing, inserted] = names.emplace(FoldCase(*codePoints), locator);
        if (!inserted) {
            scan.Errors.push_back({ERegistryError::CASE_COLLISION, locator, "path conflicts with " + existing->second});
            continue;
        }

        try {
            const std::filesystem::file_status status = std::filesystem::symlink_status(path);
            const bool isSidecar = NDetail::HasMetaSuffix(name);
            if (std::filesystem::is_symlink(status)) {
                scan.Errors.push_back({isSidecar ? ERegistryError::INVALID_METADATA : ERegistryError::INVALID_SOURCE,
                                       locator,
                                       "symlinks are forbidden in asset mounts"});
                continue;
            }
            if (std::filesystem::is_directory(status) && !isSidecar) {
                if (!ScanDirectory(root, path, relative, depth + 1, files, scan)) {
                    return false;
                }
                continue;
            }
            if (!std::filesystem::is_regular_file(status) || std::filesystem::hard_link_count(path) != 1) {
                scan.Errors.push_back({isSidecar ? ERegistryError::INVALID_METADATA : ERegistryError::INVALID_SOURCE,
                                       locator,
                                       "expected unaliased regular file or ordinary directory"});
                continue;
            }
            if (isSidecar && !name.ends_with(NDetail::META_SUFFIX)) {
                scan.Errors.push_back({ERegistryError::INVALID_METADATA, locator, "expected lowercase .meta suffix"});
                continue;
            }
            files.emplace(relative, path);
        } catch (const std::filesystem::filesystem_error& error) {
            scan.Errors.push_back({ERegistryError::INVALID_SOURCE, locator, error.code().message()});
        }
    }
    return true;
}

bool ReadDiscoveredSources(const MountedRoot& root,
                           const FilesByPath& files,
                           const AssetDiscoveryLimits& limits,
                           ScanResult& scan) {
    for (const auto& [relative, path]: files) {
        if (!relative.ends_with(NDetail::META_SUFFIX)) {
            continue;
        }
        const std::string locator = JoinLocator(root.Name, relative);
        const std::string_view stem =
                std::string_view(relative).substr(0, relative.size() - NDetail::META_SUFFIX.size());
        const auto sourceLocator = MakeAssetLocator(root.Name, stem);
        if (!sourceLocator) {
            scan.Errors.push_back({ERegistryError::INVALID_METADATA, locator, "invalid sidecar base name"});
            continue;
        }
        const auto source = files.find(stem);
        const bool hasSource =
                source != files.end() && NDetail::IsRegistrySourceName(source->second.filename().string());
        if (!hasSource) {
            scan.Orphans.push_back({ERegistryError::ORPHAN_METADATA, locator, "sidecar has no matching source"});
        }

        try {
            const std::uintmax_t size = std::filesystem::file_size(path);
            if (size > MaxMetaBytes || size > MaxMetaScanBytes - scan.MetaBytes) {
                scan.Errors.push_back(
                        {ERegistryError::LIMIT_EXCEEDED, locator, "discovery metadata byte limit exceeded"});
                return false;
            }
            scan.MetaBytes += size;
            std::filesystem::path base = path;
            base.replace_extension();
            auto metadata = ReadMeta(base);
            if (!metadata) {
                scan.Errors.push_back({ERegistryError::INVALID_METADATA, locator, std::move(metadata.error())});
                continue;
            }
            const auto [existing, inserted] = scan.Identities.emplace(metadata->Id, locator);
            if (!inserted) {
                scan.Errors.push_back({ERegistryError::DUPLICATE_ID,
                                       locator,
                                       "duplicate AssetId " + metadata->Id.ToString() + " at " + existing->second});
                continue;
            }
            if (!hasSource) {
                continue;
            }
            if (scan.Sources.size() == MAX_REGISTRY_SOURCES) {
                scan.Errors.push_back({ERegistryError::LIMIT_EXCEEDED, "", "too many discovered sources"});
                return false;
            }
            std::error_code sizeError;
            const std::uintmax_t sourceSize = std::filesystem::file_size(source->second, sizeError);
            if (sizeError) {
                scan.Errors.push_back({ERegistryError::INVALID_SOURCE, *sourceLocator, sizeError.message()});
                continue;
            }
            if (sourceSize > std::min(limits.MaxFileBytes, NDetail::MAX_FINGERPRINT_BYTES)) {
                scan.Errors.push_back({ERegistryError::LIMIT_EXCEEDED,
                                       *sourceLocator,
                                       "source fingerprint file byte limit exceeded"});
                return false;
            }
            if (sourceSize > limits.MaxTotalBytes - scan.SourceBytes) {
                scan.Errors.push_back({ERegistryError::LIMIT_EXCEEDED,
                                       *sourceLocator,
                                       "discovery fingerprint total byte limit exceeded"});
                return false;
            }
            scan.SourceBytes += static_cast<std::uint64_t>(sourceSize);
            const auto fingerprint = NDetail::FingerprintSource(source->second, static_cast<std::uint64_t>(sourceSize));
            if (!fingerprint) {
                scan.Errors.push_back({ERegistryError::INVALID_SOURCE, *sourceLocator, fingerprint.error()});
                continue;
            }
            scan.Sources.push_back({*sourceLocator, std::move(*metadata), *fingerprint});
        } catch (const std::filesystem::filesystem_error& error) {
            scan.Errors.push_back({ERegistryError::INVALID_METADATA, locator, error.code().message()});
        }
    }
    return true;
}

void SortDiagnostics(std::vector<RegistryDiagnostic>& diagnostics) {
    std::ranges::sort(diagnostics, [](const RegistryDiagnostic& first, const RegistryDiagnostic& second) {
        return std::tie(first.Locator, first.Code, first.Detail) < std::tie(second.Locator, second.Code, second.Detail);
    });
}

} // namespace

std::expected<std::string, RegistryDiagnostic> MakeAssetLocator(std::string_view mount, std::string_view relative) {
    if (!IsValidMountName(mount)) {
        return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_ROOT, "", "invalid mount name"});
    }
    if (relative.size() <= MAX_RELATIVE_BYTES && DecodeUtf8(relative)) {
        std::string_view remaining = relative;
        while (true) {
            const std::size_t separator = remaining.find('/');
            if (!IsValidComponent(remaining.substr(0, separator))) {
                break;
            }
            if (separator == std::string_view::npos) {
                return JoinLocator(mount, relative);
            }
            remaining.remove_prefix(separator + 1);
        }
    }
    return std::unexpected(RegistryDiagnostic{ERegistryError::INVALID_SOURCE,
                                              std::string(mount),
                                              "expected canonical relative UTF-8 path"});
}

std::expected<AssetDiscoveryReport, std::vector<RegistryDiagnostic>>
AssetRegistry::RefreshDiscovered(std::span<const AssetMount> mounts,
                                 const AssetTypeResolver& resolveType,
                                 const AssetDiscoveryLimits& limits) {
    std::lock_guard writerLock(m_writerMutex);
    if (mounts.size() > MAX_MOUNTS) {
        return std::unexpected(std::vector{RegistryDiagnostic{ERegistryError::LIMIT_EXCEEDED, "", "too many mounts"}});
    }
    if (!resolveType) {
        return std::unexpected(
                std::vector{RegistryDiagnostic{ERegistryError::INVALID_TYPE, "", "missing type resolver"}});
    }
    ScanResult scan;
    const std::vector<MountedRoot> roots = ResolveMounts(mounts, scan.Errors);
    if (scan.Errors.empty()) {
        for (const MountedRoot& root: roots) {
            FilesByPath files;
            if (!ScanDirectory(root, root.Directory, "", 1, files, scan) ||
                !ReadDiscoveredSources(root, files, limits, scan)) {
                break;
            }
        }
    }
    if (!scan.Errors.empty()) {
        scan.Errors.insert(scan.Errors.end(), scan.Orphans.begin(), scan.Orphans.end());
        SortDiagnostics(scan.Errors);
        return std::unexpected(std::move(scan.Errors));
    }

    auto next = std::make_shared<RegistrySnapshot>();
    const auto previous = Snapshot();
    AssetDiscoveryReport report;
    std::ranges::sort(scan.Sources, {}, &DiscoveredSource::Locator);
    for (DiscoveredSource& source: scan.Sources) {
        std::string type = resolveType(source.Locator, source.Metadata);
        if (type.empty() || type.find_first_of("\r\n") != std::string::npos) {
            scan.Errors.push_back({ERegistryError::INVALID_TYPE, source.Locator, "empty or multiline type"});
            continue;
        }
        RegistryRecord record{.Id = source.Metadata.Id,
                              .Locator = std::move(source.Locator),
                              .Type = std::move(type),
                              .Importer = std::move(source.Metadata.Importer),
                              .SchemaVersion = source.Metadata.SchemaVersion,
                              .Settings = std::move(source.Metadata.Settings)};
        next->m_sourceFingerprints.emplace(record.Id, source.Fingerprint);
        const RegistryRecord* old = previous->Find(record.Id);
        const auto oldFingerprint = previous->m_sourceFingerprints.find(record.Id);
        if (old == nullptr) {
            report.Changes.push_back({EAssetChange::ADDED, record.Id, record.Locator, {}});
        } else if (old->Locator != record.Locator) {
            report.Changes.push_back({EAssetChange::MOVED, record.Id, record.Locator, old->Locator});
        } else if (*old != record || oldFingerprint == previous->m_sourceFingerprints.end() ||
                   oldFingerprint->second != source.Fingerprint) {
            report.Changes.push_back({EAssetChange::MODIFIED, record.Id, record.Locator, {}});
        }
        if (auto diagnostic = InsertRecord(*next, std::move(record))) {
            scan.Errors.push_back(std::move(*diagnostic));
        }
    }
    if (!scan.Errors.empty()) {
        scan.Errors.insert(scan.Errors.end(), scan.Orphans.begin(), scan.Orphans.end());
        SortDiagnostics(scan.Errors);
        return std::unexpected(std::move(scan.Errors));
    }
    report.Orphans = std::move(scan.Orphans);
    SortDiagnostics(report.Orphans);

    for (const auto& [id, record]: previous->Records()) {
        if (next->Find(id) == nullptr) {
            report.Changes.push_back({EAssetChange::REMOVED, id, record.Locator, {}});
        }
    }
    std::ranges::sort(report.Changes, [](const AssetChange& first, const AssetChange& second) {
        return std::tie(first.Locator, first.Kind, first.Id) < std::tie(second.Locator, second.Kind, second.Id);
    });

    if (!report.Changes.empty()) {
        if (previous->Version() == std::numeric_limits<std::uint64_t>::max()) {
            return std::unexpected(
                    std::vector{RegistryDiagnostic{ERegistryError::LIMIT_EXCEEDED, "", "registry version exhausted"}});
        }
        next->m_subassetHistory = previous->m_subassetHistory;
        for (const auto& [identity, subasset]: previous->m_subassets) {
            const RegistryRecord* old = previous->Find(identity.first);
            const RegistryRecord* current = next->Find(identity.first);
            const auto oldFingerprint = previous->m_sourceFingerprints.find(identity.first);
            const auto currentFingerprint = next->m_sourceFingerprints.find(identity.first);
            if (old != nullptr && current != nullptr && old->Type == current->Type &&
                old->Importer == current->Importer && old->SchemaVersion == current->SchemaVersion &&
                old->Settings == current->Settings && oldFingerprint != previous->m_sourceFingerprints.end() &&
                currentFingerprint != next->m_sourceFingerprints.end() &&
                oldFingerprint->second == currentFingerprint->second) {
                next->m_subassets.emplace(identity, subasset);
            }
        }
        next->m_version = previous->Version() + 1;
        PublishSnapshot(std::move(next));
    }
    return report;
}

} // namespace NAssets

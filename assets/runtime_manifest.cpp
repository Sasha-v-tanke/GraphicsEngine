#include "runtime_manifest.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace NAssets {
namespace {

constexpr std::array<std::byte, 8> MAGIC{std::byte{'G'},
                                         std::byte{'E'},
                                         std::byte{'M'},
                                         std::byte{'A'},
                                         std::byte{'N'},
                                         std::byte{'F'},
                                         std::byte{'0'},
                                         std::byte{'1'}};
constexpr std::size_t HEADER_BYTES = 24;
constexpr std::size_t COUNT_BYTES = 8;

using RecordKey = std::pair<AssetId, std::optional<std::string>>;
using ArtifactKey = std::pair<std::string, std::string>;

ManifestDiagnostic Error(EManifestError code, AssetId id = {}, std::string detail = {}) {
    return ManifestDiagnostic{code, id, std::move(detail)};
}

class EncodedSize final {
public:
    [[nodiscard]] bool Add(std::size_t count) noexcept {
        if (count > MAX_MANIFEST_BYTES - m_size) {
            return false;
        }
        m_size += count;
        return true;
    }

    [[nodiscard]] bool AddString(std::string_view value) noexcept {
        return value.size() <= 64 && Add(1 + value.size());
    }

    [[nodiscard]] bool AddKey(const std::optional<std::string>& subassetKey) noexcept {
        return Add(17) && (!subassetKey || AddString(*subassetKey));
    }

    [[nodiscard]] std::size_t Get() const noexcept {
        return m_size;
    }

private:
    std::size_t m_size = HEADER_BYTES + COUNT_BYTES;
};

std::expected<std::size_t, ManifestDiagnostic> Preflight(std::span<const ManifestRecord> records,
                                                         std::span<const ManifestArtifact> artifacts) {
    if (records.size() > MAX_MANIFEST_RECORDS || artifacts.size() > MAX_MANIFEST_ARTIFACTS) {
        return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED));
    }
    EncodedSize size;
    for (const ManifestArtifact& artifact: artifacts) {
        if (!size.AddString(artifact.Key) || !size.AddString(artifact.Variant)) {
            return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED));
        }
    }
    std::size_t variantCount = 0;
    std::size_t dependencyCount = 0;
    for (const ManifestRecord& record: records) {
        if (record.Variants.size() > MAX_MANIFEST_PROFILES_PER_RECORD ||
            record.Variants.size() > MAX_MANIFEST_VARIANTS - variantCount ||
            record.Dependencies.size() > MAX_DEPENDENCY_EDGES - dependencyCount) {
            return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id));
        }
        variantCount += record.Variants.size();
        dependencyCount += record.Dependencies.size();
        if (!size.AddKey(record.SubassetKey) || !size.AddString(record.Type) || !size.Add(8)) {
            return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id));
        }
        for (const ManifestVariant& variant: record.Variants) {
            if (!size.AddString(variant.Profile) || !size.AddString(variant.Artifact.Key) ||
                !size.AddString(variant.Artifact.Variant)) {
                return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id));
            }
        }
        for (const ManifestDependency& dependency: record.Dependencies) {
            if (!size.AddKey(dependency.SubassetKey) || !size.AddString(dependency.Type) || !size.Add(1)) {
                return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id));
            }
        }
    }
    return size.Get();
}

bool IsArtifactKey(std::string_view key) {
    return key.size() == 64 && std::ranges::all_of(key, [](char value) {
               return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
           });
}

bool IsValidDependencyPolicy(EDependencyPolicy policy) {
    return policy == EDependencyPolicy::HARD || policy == EDependencyPolicy::SOFT ||
           policy == EDependencyPolicy::OPTIONAL;
}

bool LessVariant(const ManifestVariant& lhs, const ManifestVariant& rhs) {
    return lhs.Profile < rhs.Profile;
}

bool LessDependency(const ManifestDependency& lhs, const ManifestDependency& rhs) {
    return std::tie(lhs.Id, lhs.SubassetKey, lhs.Type, lhs.Policy) <
           std::tie(rhs.Id, rhs.SubassetKey, rhs.Type, rhs.Policy);
}

void WriteInteger(std::vector<std::byte>& bytes, std::uint64_t value, std::size_t width) {
    for (std::size_t index = 0; index < width; ++index) {
        bytes.push_back(static_cast<std::byte>((value >> (index * 8)) & 0xff));
    }
}

void WriteString(std::vector<std::byte>& bytes, std::string_view value) {
    WriteInteger(bytes, value.size(), 1);
    for (char character: value) {
        bytes.push_back(static_cast<std::byte>(character));
    }
}

void WriteKey(std::vector<std::byte>& bytes, const RecordKey& key) {
    for (std::uint8_t value: key.first.GetBytes()) {
        bytes.push_back(static_cast<std::byte>(value));
    }
    WriteInteger(bytes, key.second.has_value() ? 1 : 0, 1);
    if (key.second) {
        WriteString(bytes, *key.second);
    }
}

std::uint64_t Hash(std::span<const std::byte> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::byte value: bytes) {
        hash ^= std::to_integer<std::uint8_t>(value);
        hash *= 1099511628211ULL;
    }
    return hash;
}

class Reader final {
public:
    explicit Reader(std::span<const std::byte> bytes)
        : m_bytes(bytes) {
    }

    [[nodiscard]] bool ReadInteger(std::uint64_t& value, std::size_t width) {
        if (width > m_bytes.size() - m_offset) {
            return false;
        }
        value = 0;
        for (std::size_t index = 0; index < width; ++index) {
            value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(m_bytes[m_offset++])) << (index * 8);
        }
        return true;
    }

    [[nodiscard]] bool ReadString(std::string& value) {
        std::uint64_t length = 0;
        if (!ReadInteger(length, 1) || length > 64 || length > m_bytes.size() - m_offset) {
            return false;
        }
        value.clear();
        value.reserve(static_cast<std::size_t>(length));
        for (std::size_t index = 0; index < length; ++index) {
            value.push_back(static_cast<char>(std::to_integer<std::uint8_t>(m_bytes[m_offset++])));
        }
        return true;
    }

    [[nodiscard]] bool ReadKey(RecordKey& key) {
        if (16 > m_bytes.size() - m_offset) {
            return false;
        }
        AssetId::Bytes id{};
        for (std::uint8_t& value: id) {
            value = std::to_integer<std::uint8_t>(m_bytes[m_offset++]);
        }
        key.first = AssetId{id};
        std::uint64_t hasSubasset = 0;
        if (!ReadInteger(hasSubasset, 1) || hasSubasset > 1) {
            return false;
        }
        key.second.reset();
        if (hasSubasset != 0) {
            std::string subasset;
            if (!ReadString(subasset)) {
                return false;
            }
            key.second = std::move(subasset);
        }
        return true;
    }

    [[nodiscard]] bool AtEnd() const noexcept {
        return m_offset == m_bytes.size();
    }

private:
    std::span<const std::byte> m_bytes;
    std::size_t m_offset = 0;
};

} // namespace

std::expected<RuntimeManifest, ManifestDiagnostic> RuntimeManifest::Build(std::span<const ManifestRecord> records,
                                                                          std::span<const ManifestArtifact> artifacts) {
    const std::expected<std::size_t, ManifestDiagnostic> encodedSize = Preflight(records, artifacts);
    if (!encodedSize) {
        return std::unexpected(encodedSize.error());
    }
    RuntimeManifest result;
    result.m_records.assign(records.begin(), records.end());
    result.m_artifacts.assign(artifacts.begin(), artifacts.end());
    std::set<ArtifactKey> available;
    std::set<std::string> availableKeys;
    for (const ManifestArtifact& artifact: result.m_artifacts) {
        if (!IsArtifactKey(artifact.Key) || !IsValidAssetRefToken(artifact.Variant)) {
            return std::unexpected(Error(EManifestError::INVALID_MAPPING, {}, "invalid artifact key or variant"));
        }
        if (!available.emplace(artifact.Key, artifact.Variant).second) {
            return std::unexpected(Error(EManifestError::DUPLICATE_MAPPING, {}, "duplicate artifact"));
        }
        availableKeys.emplace(artifact.Key);
    }
    std::ranges::sort(result.m_artifacts, [](const ManifestArtifact& lhs, const ManifestArtifact& rhs) {
        return std::tie(lhs.Key, lhs.Variant) < std::tie(rhs.Key, rhs.Variant);
    });

    std::map<RecordKey, std::size_t> index;
    std::size_t variantCount = 0;
    std::size_t dependencyCount = 0;
    for (std::size_t position = 0; position < result.m_records.size(); ++position) {
        ManifestRecord& record = result.m_records[position];
        const RecordKey key{record.Id, record.SubassetKey};
        if (!IsValidAssetRefToken(record.Type) || (record.SubassetKey && !IsValidAssetRefToken(*record.SubassetKey)) ||
            record.Variants.empty()) {
            return std::unexpected(Error(EManifestError::INVALID_MAPPING, record.Id, "invalid record"));
        }
        if (record.Variants.size() > MAX_MANIFEST_PROFILES_PER_RECORD) {
            return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id, "too many profiles"));
        }
        if (!index.emplace(key, position).second) {
            return std::unexpected(Error(EManifestError::DUPLICATE_MAPPING, record.Id, "duplicate asset mapping"));
        }
        variantCount += record.Variants.size();
        dependencyCount += record.Dependencies.size();
        if (variantCount > MAX_MANIFEST_VARIANTS || dependencyCount > MAX_DEPENDENCY_EDGES) {
            return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id));
        }
        std::set<std::string> profiles;
        for (const ManifestVariant& variant: record.Variants) {
            if (!IsValidAssetRefToken(variant.Profile)) {
                return std::unexpected(Error(EManifestError::INVALID_MAPPING, record.Id, "invalid profile"));
            }
            if (!profiles.emplace(variant.Profile).second) {
                return std::unexpected(Error(EManifestError::DUPLICATE_MAPPING, record.Id, "duplicate profile"));
            }
            if (!IsArtifactKey(variant.Artifact.Key)) {
                return std::unexpected(Error(EManifestError::INVALID_MAPPING, record.Id, "invalid artifact key"));
            }
            if (!IsValidAssetRefToken(variant.Artifact.Variant)) {
                return std::unexpected(Error(EManifestError::INVALID_MAPPING, record.Id, "invalid artifact variant"));
            }
            if (!available.contains({variant.Artifact.Key, variant.Artifact.Variant})) {
                return std::unexpected(Error(availableKeys.contains(variant.Artifact.Key)
                                                     ? EManifestError::MISSING_VARIANT
                                                     : EManifestError::MISSING_ARTIFACT,
                                             record.Id));
            }
        }
        std::ranges::sort(record.Variants, LessVariant);
        std::set<std::tuple<AssetId, std::optional<std::string>, std::string>> dependencies;
        for (const ManifestDependency& dependency: record.Dependencies) {
            if (!IsValidAssetRefToken(dependency.Type) ||
                (dependency.SubassetKey && !IsValidAssetRefToken(*dependency.SubassetKey)) ||
                !IsValidDependencyPolicy(dependency.Policy) ||
                !dependencies.emplace(dependency.Id, dependency.SubassetKey, dependency.Type).second) {
                return std::unexpected(Error(EManifestError::INVALID_MAPPING, record.Id, "invalid dependency"));
            }
        }
        std::ranges::sort(record.Dependencies, LessDependency);
    }

    for (const ManifestRecord& record: result.m_records) {
        for (const ManifestDependency& dependency: record.Dependencies) {
            const auto target = index.find({dependency.Id, dependency.SubassetKey});
            if (target == index.end()) {
                if (dependency.Policy == EDependencyPolicy::HARD) {
                    return std::unexpected(Error(EManifestError::MISSING_HARD_DEPENDENCY, record.Id));
                }
                continue;
            }
            if (result.m_records[target->second].Type != dependency.Type) {
                return std::unexpected(Error(EManifestError::TYPE_MISMATCH, record.Id, "dependency type mismatch"));
            }
            if (dependency.Policy == EDependencyPolicy::HARD) {
                for (const ManifestVariant& variant: record.Variants) {
                    if (!std::ranges::binary_search(result.m_records[target->second].Variants,
                                                    variant.Profile,
                                                    {},
                                                    &ManifestVariant::Profile)) {
                        return std::unexpected(
                                Error(EManifestError::PROFILE_MISMATCH, record.Id, "hard dependency lacks profile"));
                    }
                }
            }
        }
    }

    std::vector<std::size_t> incoming(result.m_records.size());
    std::vector<std::vector<std::size_t>> consumers(result.m_records.size());
    for (std::size_t position = 0; position < result.m_records.size(); ++position) {
        for (const ManifestDependency& dependency: result.m_records[position].Dependencies) {
            if (dependency.Policy == EDependencyPolicy::HARD) {
                const std::size_t target = index.at({dependency.Id, dependency.SubassetKey});
                ++incoming[position];
                consumers[target].push_back(position);
            }
        }
    }
    std::deque<std::size_t> ready;
    for (std::size_t position = 0; position < incoming.size(); ++position) {
        if (incoming[position] == 0) {
            ready.push_back(position);
        }
    }
    std::size_t visited = 0;
    while (!ready.empty()) {
        const std::size_t position = ready.front();
        ready.pop_front();
        ++visited;
        for (std::size_t consumer: consumers[position]) {
            if (--incoming[consumer] == 0) {
                ready.push_back(consumer);
            }
        }
    }
    if (visited != incoming.size()) {
        return std::unexpected(Error(EManifestError::HARD_CYCLE));
    }
    std::ranges::sort(result.m_records, [](const ManifestRecord& lhs, const ManifestRecord& rhs) {
        return RecordKey{lhs.Id, lhs.SubassetKey} < RecordKey{rhs.Id, rhs.SubassetKey};
    });
    return result;
}

std::vector<std::byte> RuntimeManifest::Encode() const {
    const std::expected<std::size_t, ManifestDiagnostic> encodedSize = Preflight(m_records, m_artifacts);
    if (!encodedSize) {
        return {};
    }
    std::vector<std::byte> bytes;
    bytes.reserve(*encodedSize);
    bytes.resize(HEADER_BYTES);
    WriteInteger(bytes, m_artifacts.size(), 4);
    WriteInteger(bytes, m_records.size(), 4);
    for (const ManifestArtifact& artifact: m_artifacts) {
        WriteString(bytes, artifact.Key);
        WriteString(bytes, artifact.Variant);
    }
    for (const ManifestRecord& record: m_records) {
        WriteKey(bytes, {record.Id, record.SubassetKey});
        WriteString(bytes, record.Type);
        WriteInteger(bytes, record.Variants.size(), 4);
        WriteInteger(bytes, record.Dependencies.size(), 4);
        for (const ManifestVariant& variant: record.Variants) {
            WriteString(bytes, variant.Profile);
            WriteString(bytes, variant.Artifact.Key);
            WriteString(bytes, variant.Artifact.Variant);
        }
        for (const ManifestDependency& dependency: record.Dependencies) {
            WriteKey(bytes, {dependency.Id, dependency.SubassetKey});
            WriteString(bytes, dependency.Type);
            WriteInteger(bytes, static_cast<std::uint8_t>(dependency.Policy), 1);
        }
    }
    std::ranges::copy(MAGIC, bytes.begin());
    bytes[8] = std::byte{1};
    const std::uint32_t payloadSize = static_cast<std::uint32_t>(bytes.size() - HEADER_BYTES);
    for (std::size_t index = 0; index < 4; ++index) {
        bytes[12 + index] = static_cast<std::byte>((payloadSize >> (index * 8)) & 0xff);
    }
    const std::uint64_t hash = Hash(std::span(bytes).subspan(HEADER_BYTES));
    for (std::size_t index = 0; index < 8; ++index) {
        bytes[16 + index] = static_cast<std::byte>((hash >> (index * 8)) & 0xff);
    }
    return bytes;
}

std::expected<RuntimeManifest, ManifestDiagnostic> RuntimeManifest::Decode(std::span<const std::byte> bytes) {
    if (bytes.size() > MAX_MANIFEST_BYTES) {
        return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED));
    }
    if (bytes.size() < HEADER_BYTES || !std::ranges::equal(bytes.first<8>(), MAGIC)) {
        return std::unexpected(Error(EManifestError::INVALID_FORMAT));
    }
    if (bytes[8] != std::byte{1}) {
        return std::unexpected(Error(EManifestError::UNSUPPORTED_VERSION));
    }
    if (bytes[9] != std::byte{} || bytes[10] != std::byte{} || bytes[11] != std::byte{}) {
        return std::unexpected(Error(EManifestError::INVALID_FORMAT));
    }
    Reader header(bytes.subspan(12, 12));
    std::uint64_t payloadSize = 0;
    std::uint64_t checksum = 0;
    if (!header.ReadInteger(payloadSize, 4) || !header.ReadInteger(checksum, 8) ||
        payloadSize != bytes.size() - HEADER_BYTES) {
        return std::unexpected(Error(EManifestError::INVALID_FORMAT));
    }
    if (checksum != Hash(bytes.subspan(HEADER_BYTES))) {
        return std::unexpected(Error(EManifestError::INTEGRITY_FAILURE));
    }
    Reader reader(bytes.subspan(HEADER_BYTES));
    std::uint64_t artifactCount = 0;
    std::uint64_t recordCount = 0;
    if (!reader.ReadInteger(artifactCount, 4) || !reader.ReadInteger(recordCount, 4)) {
        return std::unexpected(Error(EManifestError::INVALID_FORMAT));
    }
    if (artifactCount > MAX_MANIFEST_ARTIFACTS || recordCount > MAX_MANIFEST_RECORDS) {
        return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED));
    }
    std::vector<ManifestArtifact> artifacts;
    std::vector<ManifestRecord> records;
    artifacts.reserve(static_cast<std::size_t>(artifactCount));
    records.reserve(static_cast<std::size_t>(recordCount));
    for (std::size_t index = 0; index < artifactCount; ++index) {
        ManifestArtifact artifact;
        if (!reader.ReadString(artifact.Key) || !reader.ReadString(artifact.Variant)) {
            return std::unexpected(Error(EManifestError::INVALID_FORMAT));
        }
        artifacts.push_back(std::move(artifact));
    }
    std::size_t totalVariants = 0;
    std::size_t totalDependencies = 0;
    for (std::size_t index = 0; index < recordCount; ++index) {
        ManifestRecord record;
        RecordKey key;
        std::uint64_t variants = 0;
        std::uint64_t dependencies = 0;
        if (!reader.ReadKey(key) || !reader.ReadString(record.Type) || !reader.ReadInteger(variants, 4) ||
            !reader.ReadInteger(dependencies, 4)) {
            return std::unexpected(Error(EManifestError::INVALID_FORMAT));
        }
        record.Id = key.first;
        record.SubassetKey = std::move(key.second);
        if (variants > MAX_MANIFEST_PROFILES_PER_RECORD || variants > MAX_MANIFEST_VARIANTS - totalVariants ||
            dependencies > MAX_DEPENDENCY_EDGES - totalDependencies) {
            return std::unexpected(Error(EManifestError::LIMIT_EXCEEDED, record.Id));
        }
        totalVariants += static_cast<std::size_t>(variants);
        totalDependencies += static_cast<std::size_t>(dependencies);
        for (std::size_t variantIndex = 0; variantIndex < variants; ++variantIndex) {
            ManifestVariant variant;
            if (!reader.ReadString(variant.Profile) || !reader.ReadString(variant.Artifact.Key) ||
                !reader.ReadString(variant.Artifact.Variant)) {
                return std::unexpected(Error(EManifestError::INVALID_FORMAT, record.Id));
            }
            record.Variants.push_back(std::move(variant));
        }
        for (std::size_t dependencyIndex = 0; dependencyIndex < dependencies; ++dependencyIndex) {
            ManifestDependency dependency;
            RecordKey dependencyKey;
            std::uint64_t policy = 0;
            if (!reader.ReadKey(dependencyKey) || !reader.ReadString(dependency.Type) ||
                !reader.ReadInteger(policy, 1)) {
                return std::unexpected(Error(EManifestError::INVALID_FORMAT, record.Id));
            }
            dependency.Id = dependencyKey.first;
            dependency.SubassetKey = std::move(dependencyKey.second);
            dependency.Policy = static_cast<EDependencyPolicy>(policy);
            record.Dependencies.push_back(std::move(dependency));
        }
        records.push_back(std::move(record));
    }
    if (!reader.AtEnd()) {
        return std::unexpected(Error(EManifestError::INVALID_FORMAT));
    }
    std::expected<RuntimeManifest, ManifestDiagnostic> result = Build(records, artifacts);
    if (result && result->Encode() != std::vector<std::byte>(bytes.begin(), bytes.end())) {
        return std::unexpected(Error(EManifestError::INVALID_FORMAT, {}, "noncanonical encoding"));
    }
    return result;
}

const std::vector<ManifestRecord>& RuntimeManifest::Records() const noexcept {
    return m_records;
}

const std::vector<ManifestArtifact>& RuntimeManifest::Artifacts() const noexcept {
    return m_artifacts;
}

std::expected<ResolvedAsset, ManifestDiagnostic>
RuntimeManifest::ResolveTyped(AssetId id,
                              const std::optional<std::string>& subassetKey,
                              std::string_view type,
                              std::string_view profile) const {
    if (!IsValidAssetRefToken(type) || !IsValidAssetRefToken(profile) ||
        (subassetKey && !IsValidAssetRefToken(*subassetKey))) {
        return std::unexpected(Error(EManifestError::INVALID_MAPPING, id, "invalid query"));
    }
    const RecordKey key{id, subassetKey};
    const auto position = std::ranges::lower_bound(m_records, key, {}, [](const ManifestRecord& record) {
        return RecordKey{record.Id, record.SubassetKey};
    });
    if (position == m_records.end() || RecordKey{position->Id, position->SubassetKey} != key) {
        return std::unexpected(
                Error(subassetKey ? EManifestError::MISSING_SUBASSET : EManifestError::MISSING_ASSET, id));
    }
    if (position->Type != type) {
        return std::unexpected(Error(EManifestError::TYPE_MISMATCH, id));
    }
    const auto variant = std::ranges::lower_bound(position->Variants, profile, {}, &ManifestVariant::Profile);
    if (variant == position->Variants.end() || variant->Profile != profile) {
        return std::unexpected(Error(EManifestError::PROFILE_MISMATCH, id));
    }
    std::string keyString = "asset/" + id.ToString();
    if (subassetKey) {
        keyString += "/" + *subassetKey;
    }
    return ResolvedAsset{NResources::ResourceIdentity::FromAsset(position->Type, std::move(keyString)),
                         variant->Artifact,
                         position->Dependencies};
}

std::shared_ptr<const RuntimeManifest> RuntimeManifestStore::Snapshot() const {
    std::lock_guard lock(m_mutex);
    return m_snapshot;
}

std::expected<void, ManifestDiagnostic> RuntimeManifestStore::Publish(std::span<const std::byte> bytes) {
    std::expected<RuntimeManifest, ManifestDiagnostic> candidate = RuntimeManifest::Decode(bytes);
    if (!candidate) {
        return std::unexpected(candidate.error());
    }
    std::shared_ptr<const RuntimeManifest> next = std::make_shared<const RuntimeManifest>(std::move(*candidate));
    std::lock_guard lock(m_mutex);
    m_snapshot = std::move(next);
    return {};
}

} // namespace NAssets

#pragma once

#include "asset_id.h"

#include <concepts>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace NAssets {

enum class EAssetRefError {
    INVALID_FORMAT,
    INVALID_ID,
    INVALID_TAG,
    INVALID_KEY,
    TYPE_MISMATCH,
    MISSING_ASSET,
    MISSING_SUBASSET,
    DUPLICATE_SUBASSET,
    AMBIGUOUS_PROVENANCE,
    LIMIT_EXCEEDED,
};

struct AssetRefDiagnostic final {
    EAssetRefError Code;
    AssetId Parent;
    std::string Key;
    std::string Detail;
};

// Specialize for each logical asset type with a stable, nonempty registry tag.
template<typename T>
struct AssetTypeTag;

template<typename T>
concept TaggedAsset = requires {
    { AssetTypeTag<T>::Value } -> std::convertible_to<std::string_view>;
};

[[nodiscard]] bool IsValidAssetRefToken(std::string_view value) noexcept;

template<TaggedAsset T>
struct AssetRef final {
    AssetId Id;
    std::optional<std::string> SubassetKey;

    [[nodiscard]] friend bool operator==(const AssetRef&, const AssetRef&) = default;
};

template<TaggedAsset T>
[[nodiscard]] std::expected<std::string, AssetRefDiagnostic> SerializeAssetRef(const AssetRef<T>& ref) {
    const std::string_view tag = AssetTypeTag<T>::Value;
    if (!IsValidAssetRefToken(tag)) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_TAG, ref.Id, {}, "invalid type tag"});
    }
    if (ref.SubassetKey && !IsValidAssetRefToken(*ref.SubassetKey)) {
        return std::unexpected(
                AssetRefDiagnostic{EAssetRefError::INVALID_KEY, ref.Id, *ref.SubassetKey, "invalid subasset key"});
    }
    std::string result = "asset_id=" + ref.Id.ToString() + "\ntype=" + std::string(tag) + "\n";
    if (ref.SubassetKey) {
        result += "subasset=" + *ref.SubassetKey + "\n";
    }
    return result;
}

template<TaggedAsset T>
[[nodiscard]] std::expected<AssetRef<T>, AssetRefDiagnostic> ParseAssetRef(std::string_view value) {
    constexpr std::string_view idPrefix = "asset_id=";
    constexpr std::string_view typePrefix = "type=";
    constexpr std::string_view keyPrefix = "subasset=";
    if (value.size() > 256 || !value.starts_with(idPrefix)) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_FORMAT, {}, {}, "invalid AssetRef"});
    }
    const std::size_t idEnd = value.find('\n');
    if (idEnd == std::string_view::npos) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_FORMAT, {}, {}, "missing type field"});
    }
    const auto id = AssetId::Parse(value.substr(idPrefix.size(), idEnd - idPrefix.size()));
    if (!id) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_ID, {}, {}, id.error()});
    }
    value.remove_prefix(idEnd + 1);
    if (!value.starts_with(typePrefix)) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_FORMAT, *id, {}, "missing type field"});
    }
    const std::size_t typeEnd = value.find('\n');
    if (typeEnd == std::string_view::npos) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_FORMAT, *id, {}, "unterminated type"});
    }
    const std::string_view tag = value.substr(typePrefix.size(), typeEnd - typePrefix.size());
    if (!IsValidAssetRefToken(tag) || !IsValidAssetRefToken(AssetTypeTag<T>::Value)) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_TAG, *id, {}, "invalid type tag"});
    }
    if (tag != AssetTypeTag<T>::Value) {
        return std::unexpected(AssetRefDiagnostic{EAssetRefError::TYPE_MISMATCH, *id, {}, "type mismatch"});
    }
    value.remove_prefix(typeEnd + 1);
    AssetRef<T> parsedRef{.Id = *id, .SubassetKey = std::nullopt};
    if (!value.empty()) {
        if (!value.starts_with(keyPrefix) || !value.ends_with('\n')) {
            return std::unexpected(
                    AssetRefDiagnostic{EAssetRefError::INVALID_FORMAT, *id, {}, "invalid subasset field"});
        }
        const std::string_view key = value.substr(keyPrefix.size(), value.size() - keyPrefix.size() - 1);
        if (!IsValidAssetRefToken(key)) {
            return std::unexpected(AssetRefDiagnostic{EAssetRefError::INVALID_KEY, *id, {}, "invalid subasset key"});
        }
        parsedRef.SubassetKey = key;
    }
    return parsedRef;
}

} // namespace NAssets

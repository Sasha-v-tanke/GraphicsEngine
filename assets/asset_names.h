#pragma once

#include <cstddef>
#include <string_view>

namespace NAssets::NDetail {

inline constexpr std::string_view META_SUFFIX = ".meta";
inline constexpr std::string_view META_LOCK_NAME = ".asset-meta.lock";
inline constexpr std::string_view TEMPORARY_META_MARKER = ".meta.tmp.";

[[nodiscard]] constexpr bool HasMetaSuffix(std::string_view name) {
    if (name.size() < META_SUFFIX.size()) {
        return false;
    }
    name.remove_prefix(name.size() - META_SUFFIX.size());
    for (std::size_t index = 0; index < name.size(); ++index) {
        const char character = name[index];
        const char lower = character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
        if (lower != META_SUFFIX[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool IsRegistrySourceName(std::string_view name) {
    return name != META_LOCK_NAME && !HasMetaSuffix(name);
}

} // namespace NAssets::NDetail

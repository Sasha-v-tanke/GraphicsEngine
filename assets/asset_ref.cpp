#include "asset_ref.h"

#include <algorithm>

namespace NAssets {

bool IsValidAssetRefToken(std::string_view value) noexcept {
    if (value.empty() || value.size() > 64) {
        return false;
    }
    const auto isLetter = [](char character) { return character >= 'a' && character <= 'z'; };
    if (!isLetter(value.front())) {
        return false;
    }
    return std::ranges::all_of(value, [isLetter](char character) {
        return isLetter(character) || (character >= '0' && character <= '9') || character == '_' || character == '-';
    });
}

} // namespace NAssets

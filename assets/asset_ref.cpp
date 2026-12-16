#include "asset_ref.h"

namespace NAssets {

bool IsValidAssetRefToken(std::string_view value) noexcept {
    if (value.empty() || value.size() > 64) {
        return false;
    }
    const auto isLetter = [](char character) { return character >= 'a' && character <= 'z'; };
    if (!isLetter(value.front())) {
        return false;
    }
    for (char character: value) {
        if (!isLetter(character) && !(character >= '0' && character <= '9') && character != '_' && character != '-') {
            return false;
        }
    }
    return true;
}

} // namespace NAssets

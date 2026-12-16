#include <string_view>

#include <GraphicsEngine/assets/asset_ref.h>
#include <GraphicsEngine/assets/asset_registry.h>

struct ConsumerMesh final {};

namespace NAssets {

template<>
struct AssetTypeTag<ConsumerMesh> {
    static constexpr std::string_view Value = "mesh";
};

} // namespace NAssets

int main() {
    const NAssets::AssetRef<ConsumerMesh> ref{*NAssets::AssetId::Parse("0123456789abcdef0123456789abcdef"), "body"};
    const auto encoded = NAssets::SerializeAssetRef(ref);
    if (!encoded || NAssets::ParseAssetRef<ConsumerMesh>(*encoded) != ref) {
        return 1;
    }
    NAssets::AssetRegistry registry;
    const auto missing = registry.Snapshot()->Resolve(ref);
    return !missing && missing.error().Code == NAssets::EAssetRefError::MISSING_ASSET ? 0 : 1;
}

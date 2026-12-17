#include <string_view>

#include <GraphicsEngine/assets/asset_ref.h>
#include <GraphicsEngine/assets/asset_registry.h>
#include <GraphicsEngine/assets/dependency_graph.h>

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
    NAssets::DependencyGraph graph;
    const auto updated = graph.Update(registry.Snapshot(), {});
    return !missing && missing.error().Code == NAssets::EAssetRefError::MISSING_ASSET && updated &&
                           graph.Snapshot()->TopologicalOrder().empty()
                 ? 0
                 : 1;
}

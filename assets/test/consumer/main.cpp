#include <span>
#include <string>
#include <string_view>

#include <GraphicsEngine/assets/asset_ref.h>
#include <GraphicsEngine/assets/asset_registry.h>
#include <GraphicsEngine/assets/dependency_graph.h>
#include <GraphicsEngine/assets/runtime_manifest.h>
#include <GraphicsEngine/resources/resource_manager.h>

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
    const NAssets::ManifestArtifact artifact{std::string(64, 'a'), "base"};
    const NAssets::ManifestRecord record{ref.Id, "body", "mesh", {{"desktop", artifact}}, {}};
    const auto manifest = NAssets::RuntimeManifest::Build(std::span(&record, 1), std::span(&artifact, 1));
    if (!manifest || !NAssets::RuntimeManifest::Decode(manifest->Encode())) {
        return 2;
    }
    const auto resolved = manifest->Resolve(ref, "desktop");
    if (!resolved || resolved->Identity.GetDomain() != NResources::EResourceIdentityDomain::ASSET) {
        return 3;
    }
    NResources::ResourceManager resources;
    const auto asset = resources.Request<ConsumerMesh>(resolved->Identity);
    const auto legacy = resources.Request<ConsumerMesh>(
            NResources::ResourceIdentity::FromPath("mesh", "asset/0123456789abcdef0123456789abcdef/body"));
    if (asset == legacy) {
        return 4;
    }
    return !missing && missing.error().Code == NAssets::EAssetRefError::MISSING_ASSET && updated &&
                           graph.Snapshot()->TopologicalOrder().empty()
                 ? 0
                 : 1;
}

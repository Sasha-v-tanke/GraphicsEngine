#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <GraphicsEngine/assets/runtime_manifest.h>
#include <gtest/gtest.h>

namespace {

struct Mesh final {};
struct Material final {};

} // namespace

namespace NAssets {

template<>
struct AssetTypeTag<Mesh> {
    static constexpr std::string_view Value = "mesh";
};

template<>
struct AssetTypeTag<Material> {
    static constexpr std::string_view Value = "material";
};

} // namespace NAssets

namespace {

const NAssets::AssetId FIRST = *NAssets::AssetId::Parse("0123456789abcdef0123456789abcdef");
const NAssets::AssetId SECOND = *NAssets::AssetId::Parse("fedcba9876543210fedcba9876543210");
const std::string KEY_A(64, 'a');
const std::string KEY_B(64, 'b');

std::vector<NAssets::ManifestArtifact> Artifacts() {
    return {{KEY_A, "base"}, {KEY_B, "mobile"}};
}

std::vector<NAssets::ManifestRecord> Records() {
    return {
            {FIRST,
             "body",
             "mesh",
             {{"desktop", {KEY_A, "base"}}, {"mobile", {KEY_B, "mobile"}}},
             {{SECOND, std::nullopt, "material", NAssets::EDependencyPolicy::HARD},
              {SECOND, "paint", "material", NAssets::EDependencyPolicy::SOFT},
              {SECOND, "missing", "material", NAssets::EDependencyPolicy::OPTIONAL}}},
            {SECOND, std::nullopt, "material", {{"desktop", {KEY_A, "base"}}, {"mobile", {KEY_B, "mobile"}}}, {}},
    };
}

void RewriteHash(std::vector<std::byte>& bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t index = 24; index < bytes.size(); ++index) {
        hash ^= std::to_integer<std::uint8_t>(bytes[index]);
        hash *= 1099511628211ULL;
    }
    for (std::size_t index = 0; index < 8; ++index) {
        bytes[16 + index] = static_cast<std::byte>((hash >> (index * 8)) & 0xff);
    }
}

TEST(RuntimeManifest, RoundTripDeterminismAndResolution) {
    const std::vector<NAssets::ManifestRecord> records = Records();
    const std::vector<NAssets::ManifestArtifact> artifacts = Artifacts();
    const auto manifest = NAssets::RuntimeManifest::Build(records, artifacts);
    ASSERT_TRUE(manifest);
    const std::vector<std::byte> bytes = manifest->Encode();
    ASSERT_FALSE(bytes.empty());
    const auto decoded = NAssets::RuntimeManifest::Decode(bytes);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->Encode(), bytes);

    std::vector<NAssets::ManifestRecord> reordered(records.rbegin(), records.rend());
    std::ranges::reverse(reordered.back().Variants);
    std::ranges::reverse(reordered.back().Dependencies);
    const std::vector<NAssets::ManifestArtifact> reversedArtifacts(artifacts.rbegin(), artifacts.rend());
    const auto reorderedManifest = NAssets::RuntimeManifest::Build(reordered, reversedArtifacts);
    ASSERT_TRUE(reorderedManifest);
    EXPECT_EQ(reorderedManifest->Encode(), bytes);

    const auto desktop = decoded->Resolve(NAssets::AssetRef<Mesh>{FIRST, "body"}, "desktop");
    const auto mobile = decoded->Resolve(NAssets::AssetRef<Mesh>{FIRST, "body"}, "mobile");
    const auto untyped = decoded->ResolveTyped(FIRST, std::optional<std::string>{"body"}, "mesh", "desktop");
    ASSERT_TRUE(desktop);
    ASSERT_TRUE(mobile);
    ASSERT_TRUE(untyped);
    EXPECT_EQ(desktop->Identity, untyped->Identity);
    EXPECT_EQ(desktop->Identity, mobile->Identity);
    EXPECT_EQ(desktop->Identity.GetDomain(), NResources::EResourceIdentityDomain::ASSET);
    EXPECT_EQ(desktop->Identity.GetScope(), NResources::EResourceIdentityScope::GLOBAL);
    EXPECT_EQ(desktop->Identity.GetResourceType(), "mesh");
    EXPECT_EQ(desktop->Identity.GetCanonicalLocalKey(), "asset/" + FIRST.ToString() + "/body");
    EXPECT_NE(desktop->Identity, (NResources::ResourceIdentity{"mesh", "asset/" + FIRST.ToString() + "/body"}));
    EXPECT_EQ(desktop->Artifact, (NAssets::ManifestArtifact{KEY_A, "base"}));
    EXPECT_EQ(mobile->Artifact, (NAssets::ManifestArtifact{KEY_B, "mobile"}));
    ASSERT_EQ(desktop->Dependencies.size(), 3);
    EXPECT_EQ(desktop->Dependencies[0].Policy, NAssets::EDependencyPolicy::HARD);
    EXPECT_EQ(desktop->Dependencies[1].Policy, NAssets::EDependencyPolicy::OPTIONAL);
    EXPECT_EQ(desktop->Dependencies[2].Policy, NAssets::EDependencyPolicy::SOFT);
    EXPECT_EQ(NResources::ResourceIdentity::FromPath("mesh", "a/../b").GetKey(), "b");
}

TEST(RuntimeManifest, RejectsInvalidReferencesAndArtifacts) {
    const auto manifest = NAssets::RuntimeManifest::Build(Records(), Artifacts());
    ASSERT_TRUE(manifest);
    EXPECT_EQ(manifest->Resolve(NAssets::AssetRef<Material>{FIRST, "body"}, "desktop").error().Code,
              NAssets::EManifestError::TYPE_MISMATCH);
    EXPECT_EQ(manifest->Resolve(NAssets::AssetRef<Mesh>{FIRST, "absent"}, "desktop").error().Code,
              NAssets::EManifestError::MISSING_SUBASSET);
    EXPECT_EQ(manifest->Resolve(NAssets::AssetRef<Mesh>{FIRST, "body"}, "server").error().Code,
              NAssets::EManifestError::PROFILE_MISMATCH);
    std::vector<NAssets::ManifestRecord> records = Records();
    records[0].Variants[0].Artifact.Key = std::string(64, 'c');
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code,
              NAssets::EManifestError::MISSING_ARTIFACT);
    records[0].Variants[0].Artifact = {KEY_A, "other"};
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code,
              NAssets::EManifestError::MISSING_VARIANT);
    records = Records();
    records[0].Dependencies[0].Id = *NAssets::AssetId::Parse("11111111111111111111111111111111");
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code,
              NAssets::EManifestError::MISSING_HARD_DEPENDENCY);
    records = Records();
    records[1].Dependencies.push_back({FIRST, "body", "mesh", NAssets::EDependencyPolicy::HARD});
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code, NAssets::EManifestError::HARD_CYCLE);
    records = Records();
    records[0].Dependencies[0].Type = "mesh";
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code,
              NAssets::EManifestError::TYPE_MISMATCH);
    records = Records();
    records[1].Variants.pop_back();
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code,
              NAssets::EManifestError::PROFILE_MISMATCH);
    records = Records();
    for (std::size_t index = 0; index <= NAssets::MAX_MANIFEST_PROFILES_PER_RECORD; ++index) {
        records[0].Variants.push_back({"profile" + std::to_string(index), {KEY_A, "base"}});
    }
    EXPECT_EQ(NAssets::RuntimeManifest::Build(records, Artifacts()).error().Code,
              NAssets::EManifestError::LIMIT_EXCEEDED);
}

TEST(RuntimeManifest, BoundedDecoderAndAtomicPublication) {
    const auto manifest = NAssets::RuntimeManifest::Build(Records(), Artifacts());
    ASSERT_TRUE(manifest);
    const std::vector<std::byte> valid = manifest->Encode();
    NAssets::RuntimeManifestStore store;
    ASSERT_TRUE(store.Publish(valid));
    const std::shared_ptr<const NAssets::RuntimeManifest> original = store.Snapshot();
    ASSERT_NE(original, nullptr);

    std::vector<std::byte> damaged = valid;
    damaged[12] ^= std::byte{1};
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::INVALID_FORMAT);
    EXPECT_EQ(store.Snapshot(), original);
    damaged = valid;
    damaged.back() ^= std::byte{1};
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::INTEGRITY_FAILURE);
    EXPECT_EQ(store.Snapshot(), original);
    damaged = valid;
    damaged[8] = std::byte{2};
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::UNSUPPORTED_VERSION);
    damaged = valid;
    damaged.resize(27);
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::INVALID_FORMAT);
    damaged = valid;
    damaged[32] = std::byte{255};
    RewriteHash(damaged);
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::INVALID_FORMAT);
    damaged = valid;
    damaged[24] = std::byte{255};
    damaged[25] = std::byte{255};
    damaged[26] = std::byte{255};
    damaged[27] = std::byte{255};
    RewriteHash(damaged);
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::LIMIT_EXCEEDED);
    damaged.resize(NAssets::MAX_MANIFEST_BYTES + 1);
    EXPECT_EQ(store.Publish(damaged).error().Code, NAssets::EManifestError::LIMIT_EXCEEDED);
    EXPECT_EQ(store.Snapshot(), original);
}

} // namespace

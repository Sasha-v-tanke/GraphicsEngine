#include "GraphicsEngine/assets/asset_registry.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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

constexpr std::string_view FIRST_ID = "0123456789abcdef0123456789abcdef";
constexpr std::string_view SECOND_ID = "fedcba9876543210fedcba9876543210";

class AssetRefFixture: public ::testing::Test {
protected:
    void SetUp() override {
        m_root = std::filesystem::temp_directory_path() / "graphics-engine-asset-ref-test";
        std::filesystem::remove_all(m_root);
        std::filesystem::create_directories(m_root);
        Add("first.obj", FIRST_ID);
        Add("second.obj", SECOND_ID);
        ASSERT_TRUE(m_registry.Refresh(m_root, {{"first.obj", "scene"}, {"second.obj", "scene"}}));
    }

    void TearDown() override {
        std::filesystem::remove_all(m_root);
    }

    void Add(std::string_view name, std::string_view identity) {
        std::ofstream(m_root / name) << "source";
        ASSERT_TRUE(NAssets::CreateMeta(m_root,
                                        name,
                                        NAssets::AssetMeta{.Id = *NAssets::AssetId::Parse(identity),
                                                           .Importer = "fixture",
                                                           .SchemaVersion = 1,
                                                           .Settings = {}}));
    }

    NAssets::AssetRegistry m_registry;
    std::filesystem::path m_root;
};

TEST_F(AssetRefFixture, RoundTripRejectsInvalidFieldsAndTags) {
    const NAssets::AssetRef<Mesh> ref{*NAssets::AssetId::Parse(FIRST_ID), "body"};
    const auto encoded = NAssets::SerializeAssetRef(ref);
    ASSERT_TRUE(encoded);
    EXPECT_EQ(NAssets::ParseAssetRef<Mesh>(*encoded), ref);
    EXPECT_EQ(NAssets::ParseAssetRef<Mesh>("asset_id=oops\ntype=mesh\n").error().Code,
              NAssets::EAssetRefError::INVALID_ID);
    EXPECT_EQ(NAssets::ParseAssetRef<Mesh>("asset_id=0123456789abcdef0123456789abcdef\ntype=\n").error().Code,
              NAssets::EAssetRefError::INVALID_TAG);
    EXPECT_EQ(NAssets::ParseAssetRef<Mesh>("asset_id=0123456789abcdef0123456789abcdef\n").error().Code,
              NAssets::EAssetRefError::INVALID_FORMAT);
    EXPECT_EQ(NAssets::ParseAssetRef<Material>(*encoded).error().Code, NAssets::EAssetRefError::TYPE_MISMATCH);
    EXPECT_EQ(NAssets::ParseAssetRef<Mesh>(*encoded + "extra=1\n").error().Code, NAssets::EAssetRefError::INVALID_KEY);
    EXPECT_EQ(NAssets::SerializeAssetRef(NAssets::AssetRef<Mesh>{ref.Id, "0"}).error().Code,
              NAssets::EAssetRefError::INVALID_KEY);
    EXPECT_EQ(NAssets::SerializeAssetRef(NAssets::AssetRef<Mesh>{ref.Id, "node/0"}).error().Code,
              NAssets::EAssetRefError::INVALID_KEY);
}

TEST_F(AssetRefFixture, ReorderRenameAndSameKeyDifferentParents) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const NAssets::AssetId second = *NAssets::AssetId::Parse(SECOND_ID);
    const std::vector<NAssets::SubassetRecord> ordered{
            {first, "body", "mesh_body", "mesh"},
            {first, "paint", "material_paint", "material"},
            {second, "body", "mesh_body", "mesh"},
    };
    ASSERT_TRUE(m_registry.PublishSubassets(ordered));
    const std::shared_ptr<const NAssets::RegistrySnapshot> old = m_registry.Snapshot();
    EXPECT_TRUE(old->Resolve(NAssets::AssetRef<Mesh>{first, "body"}));
    EXPECT_TRUE(old->Resolve(NAssets::AssetRef<Mesh>{second, "body"}));
    EXPECT_EQ(old->Resolve(NAssets::AssetRef<Material>{first, "body"}).error().Code,
              NAssets::EAssetRefError::TYPE_MISMATCH);
    EXPECT_EQ(old->Resolve(NAssets::AssetRef<Mesh>{first, "absent"}).error().Code,
              NAssets::EAssetRefError::MISSING_SUBASSET);
    EXPECT_EQ(old->Resolve(NAssets::AssetRef<Mesh>{first, std::nullopt}).error().Code,
              NAssets::EAssetRefError::TYPE_MISMATCH);

    const std::vector<NAssets::SubassetRecord> reordered{ordered.rbegin(), ordered.rend()};
    ASSERT_TRUE(m_registry.PublishSubassets(reordered));
    std::filesystem::rename(m_root / "first.obj", m_root / "renamed.obj");
    std::filesystem::rename(m_root / "first.obj.meta", m_root / "renamed.obj.meta");
    ASSERT_TRUE(m_registry.Refresh(m_root, {{"renamed.obj", "scene"}, {"second.obj", "scene"}}));
    EXPECT_TRUE(m_registry.Snapshot()->Resolve(NAssets::AssetRef<Mesh>{first, "body"}));
    EXPECT_EQ(m_registry.Snapshot()->Find(first)->Locator, "renamed.obj");
    EXPECT_EQ(old->Find(first)->Locator, "first.obj");
}

TEST_F(AssetRefFixture, FailedPublicationRollsBackAndOldSnapshotSurvives) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const NAssets::AssetId missing = *NAssets::AssetId::Parse("11111111111111111111111111111111");
    const std::array initial{NAssets::SubassetRecord{first, "body", "mesh_body", "mesh"}};
    ASSERT_TRUE(m_registry.PublishSubassets(initial));
    const std::shared_ptr<const NAssets::RegistrySnapshot> old = m_registry.Snapshot();
    const std::vector<NAssets::SubassetRecord> duplicate{
            {first, "new_body", "one", "mesh"},
            {first, "new_body", "two", "mesh"},
    };
    EXPECT_EQ(m_registry.PublishSubassets(duplicate).error().back().Code, NAssets::EAssetRefError::DUPLICATE_SUBASSET);
    const std::vector<NAssets::SubassetRecord> ambiguous{
            {first, "one", "same", "mesh"},
            {first, "two", "same", "mesh"},
    };
    EXPECT_EQ(m_registry.PublishSubassets(ambiguous).error().back().Code,
              NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    const std::array unknown{NAssets::SubassetRecord{missing, "body", "body", "mesh"}};
    EXPECT_EQ(m_registry.PublishSubassets(unknown).error().front().Code, NAssets::EAssetRefError::MISSING_ASSET);
    const std::array changedKey{NAssets::SubassetRecord{first, "renamed", "mesh_body", "mesh"}};
    EXPECT_EQ(m_registry.PublishSubassets(changedKey).error().front().Code,
              NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(m_registry.Snapshot(), old);
    ASSERT_TRUE(m_registry.PublishSubassets(std::span<const NAssets::SubassetRecord>{}));
    EXPECT_EQ(m_registry.Snapshot()->FindSubasset(first, "body"), nullptr);
    EXPECT_NE(old->FindSubasset(first, "body"), nullptr);
}

TEST_F(AssetRefFixture, RejectsKeyReassignmentWithoutPublishing) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const std::array original{NAssets::SubassetRecord{first, "body", "mesh_body", "mesh"}};
    ASSERT_TRUE(m_registry.PublishSubassets(original));
    const std::shared_ptr<const NAssets::RegistrySnapshot> before = m_registry.Snapshot();
    const std::array replacement{NAssets::SubassetRecord{first, "body", "different_body", "mesh"}};
    const auto rejected = m_registry.PublishSubassets(replacement);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().front().Code, NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(m_registry.Snapshot(), before);
    EXPECT_EQ(before->FindSubasset(first, "body")->Provenance, "mesh_body");
}

TEST_F(AssetRefFixture, DiscoveryInvalidationKeepsIdentityThroughReorderAndReimport) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const std::array mounts{NAssets::AssetMount{"sdk", m_root}};
    const auto resolveType = [](std::string_view, const NAssets::AssetMeta&) { return "scene"; };
    ASSERT_TRUE(m_registry.RefreshDiscovered(mounts, resolveType));
    const std::array original{
            NAssets::SubassetRecord{first, "body", "mesh_body", "mesh"},
            NAssets::SubassetRecord{first, "paint", "material_paint", "material"},
    };
    ASSERT_TRUE(m_registry.PublishSubassets(original));
    const std::shared_ptr<const NAssets::RegistrySnapshot> before = m_registry.Snapshot();

    std::ofstream(m_root / "first.obj", std::ios::trunc) << "paint,body";
    const auto changed = m_registry.RefreshDiscovered(mounts, resolveType);
    ASSERT_TRUE(changed);
    ASSERT_EQ(changed->Changes.size(), 1);
    EXPECT_EQ(changed->Changes.front().Kind, NAssets::EAssetChange::MODIFIED);
    const std::shared_ptr<const NAssets::RegistrySnapshot> invalidated = m_registry.Snapshot();
    EXPECT_EQ(invalidated->FindSubasset(first, "body"), nullptr);
    EXPECT_EQ(invalidated->Resolve(NAssets::AssetRef<Mesh>{first, "body"}).error().Code,
              NAssets::EAssetRefError::MISSING_SUBASSET);
    EXPECT_NE(before->FindSubasset(first, "body"), nullptr);

    const std::array changedKey{NAssets::SubassetRecord{first, "new_body", "mesh_body", "mesh"}};
    const auto rejected = m_registry.PublishSubassets(changedKey);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().front().Code, NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(m_registry.Snapshot(), invalidated);

    const std::array reassigned{NAssets::SubassetRecord{first, "body", "other_mesh", "mesh"}};
    const auto rejectedReassignment = m_registry.PublishSubassets(reassigned);
    ASSERT_FALSE(rejectedReassignment);
    EXPECT_EQ(rejectedReassignment.error().front().Code, NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(m_registry.Snapshot(), invalidated);

    const std::array reordered{original[1], original[0]};
    ASSERT_TRUE(m_registry.PublishSubassets(reordered));
    EXPECT_TRUE(m_registry.Snapshot()->Resolve(NAssets::AssetRef<Mesh>{first, "body"}));
    EXPECT_EQ(m_registry.Snapshot()->FindSubasset(first, "body")->Provenance, "mesh_body");
}

TEST_F(AssetRefFixture, DeletedKeyRemainsReservedAndOversizedFieldsFailBeforeStaging) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const std::array original{NAssets::SubassetRecord{first, "body", "mesh_body", "mesh"}};
    ASSERT_TRUE(m_registry.PublishSubassets(original));
    ASSERT_TRUE(m_registry.PublishSubassets(std::span<const NAssets::SubassetRecord>{}));
    const std::shared_ptr<const NAssets::RegistrySnapshot> deleted = m_registry.Snapshot();
    EXPECT_EQ(deleted->FindSubasset(first, "body"), nullptr);

    const std::array reassigned{NAssets::SubassetRecord{first, "body", "other_mesh", "mesh"}};
    const auto rejected = m_registry.PublishSubassets(reassigned);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().front().Code, NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(m_registry.Snapshot(), deleted);

    const std::array oversized{NAssets::SubassetRecord{first, std::string(4096, 'a'), "new_mesh", "mesh"}};
    const auto invalid = m_registry.PublishSubassets(oversized);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().front().Code, NAssets::EAssetRefError::INVALID_KEY);
    EXPECT_TRUE(invalid.error().front().Key.empty());
    EXPECT_EQ(m_registry.Snapshot(), deleted);

    ASSERT_TRUE(m_registry.PublishSubassets(original));
    EXPECT_EQ(m_registry.Snapshot()->FindSubasset(first, "body")->Provenance, "mesh_body");
}

TEST_F(AssetRefFixture, PublicRefreshInvalidatesRemovedSubassetWithUnchangedMeta) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    std::ofstream(m_root / "first.obj", std::ios::trunc) << "a,b";
    ASSERT_TRUE(m_registry.Refresh(m_root, {{"first.obj", "scene"}, {"second.obj", "scene"}}));
    const std::array original{NAssets::SubassetRecord{first, "mesh_a", "a", "mesh"}};
    ASSERT_TRUE(m_registry.PublishSubassets(original));
    const std::shared_ptr<const NAssets::RegistrySnapshot> before = m_registry.Snapshot();

    std::ofstream(m_root / "first.obj", std::ios::trunc) << "b";
    ASSERT_TRUE(m_registry.Refresh(m_root, {{"first.obj", "scene"}, {"second.obj", "scene"}}));
    const auto after = m_registry.Snapshot();
    EXPECT_EQ(after->Resolve(NAssets::AssetRef<Mesh>{first, "mesh_a"}).error().Code,
              NAssets::EAssetRefError::MISSING_SUBASSET);
    EXPECT_TRUE(before->Resolve(NAssets::AssetRef<Mesh>{first, "mesh_a"}));

    const std::array reassigned{NAssets::SubassetRecord{first, "mesh_a", "b", "mesh"}};
    const auto rejected = m_registry.PublishSubassets(reassigned);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().front().Code, NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(m_registry.Snapshot(), after);
}

TEST_F(AssetRefFixture, PublicRefreshInvalidatesUnverifiableSource) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const std::array original{NAssets::SubassetRecord{first, "mesh_a", "a", "mesh"}};
    ASSERT_TRUE(m_registry.PublishSubassets(original));
    const auto before = m_registry.Snapshot();

    std::filesystem::resize_file(m_root / "first.obj", NAssets::AssetDiscoveryLimits{}.MaxFileBytes + 1);
    ASSERT_TRUE(m_registry.Refresh(m_root, {{"first.obj", "scene"}, {"second.obj", "scene"}}));
    EXPECT_EQ(m_registry.Snapshot()->Resolve(NAssets::AssetRef<Mesh>{first, "mesh_a"}).error().Code,
              NAssets::EAssetRefError::MISSING_SUBASSET);
    EXPECT_TRUE(before->Resolve(NAssets::AssetRef<Mesh>{first, "mesh_a"}));
}

TEST_F(AssetRefFixture, SourceImporterKeepsIdentityAcrossRegistryReconstruction) {
    const NAssets::AssetId first = *NAssets::AssetId::Parse(FIRST_ID);
    const NAssets::AssetId second = *NAssets::AssetId::Parse(SECOND_ID);
    const auto sources = std::vector<NAssets::RegistrySource>{{"first.obj", "scene"}, {"second.obj", "scene"}};
    const auto writeSource = [this](std::string_view name, std::string_view content) {
        std::ofstream(m_root / name, std::ios::trunc) << content;
    };
    const auto readSource = [this](NAssets::AssetId parent, std::string_view name) {
        std::vector<NAssets::SubassetRecord> rows;
        std::ifstream source(m_root / name);
        EXPECT_TRUE(source.is_open());
        std::string provenance;
        while (std::getline(source, provenance, ',')) {
            rows.push_back({parent, "mesh_" + provenance, provenance, "mesh"});
        }
        return rows;
    };
    const auto import = [&](NAssets::AssetRegistry& registry) {
        auto rows = readSource(first, "first.obj");
        auto other = readSource(second, "second.obj");
        rows.insert(rows.end(), other.begin(), other.end());
        return registry.PublishSubassets(rows);
    };

    writeSource("first.obj", "a,b");
    writeSource("second.obj", "a");
    std::string serialized;
    {
        NAssets::AssetRegistry registryA;
        ASSERT_TRUE(registryA.Refresh(m_root, sources));
        ASSERT_TRUE(import(registryA));
        const auto encoded = NAssets::SerializeAssetRef(NAssets::AssetRef<Mesh>{first, "mesh_a"});
        ASSERT_TRUE(encoded);
        serialized = *encoded;
    }

    writeSource("first.obj", "b,a");
    NAssets::AssetRegistry registryB;
    ASSERT_TRUE(registryB.Refresh(m_root, sources));
    ASSERT_TRUE(import(registryB));
    const auto restored = NAssets::ParseAssetRef<Mesh>(serialized);
    ASSERT_TRUE(restored);
    EXPECT_TRUE(registryB.Snapshot()->Resolve(*restored));
    EXPECT_TRUE(registryB.Snapshot()->Resolve(NAssets::AssetRef<Mesh>{second, "mesh_a"}));

    writeSource("first.obj", "b");
    ASSERT_TRUE(registryB.Refresh(m_root, sources));
    EXPECT_EQ(registryB.Snapshot()->Resolve(*restored).error().Code, NAssets::EAssetRefError::MISSING_SUBASSET);
    ASSERT_TRUE(import(registryB));
    EXPECT_EQ(registryB.Snapshot()->Resolve(*restored).error().Code, NAssets::EAssetRefError::MISSING_SUBASSET);

    writeSource("first.obj", "b,c");
    ASSERT_TRUE(registryB.Refresh(m_root, sources));
    ASSERT_TRUE(import(registryB));
    EXPECT_EQ(registryB.Snapshot()->Resolve(*restored).error().Code, NAssets::EAssetRefError::MISSING_SUBASSET);
    EXPECT_TRUE(registryB.Snapshot()->Resolve(NAssets::AssetRef<Mesh>{first, "mesh_c"}));

    writeSource("first.obj", "b,c,a");
    ASSERT_TRUE(registryB.Refresh(m_root, sources));
    ASSERT_TRUE(import(registryB));
    EXPECT_TRUE(registryB.Snapshot()->Resolve(*restored));

    writeSource("first.obj", "b,c,a,a");
    ASSERT_TRUE(registryB.Refresh(m_root, sources));
    const auto invalidated = registryB.Snapshot();
    const auto ambiguous = import(registryB);
    ASSERT_FALSE(ambiguous);
    EXPECT_EQ(ambiguous.error().front().Code, NAssets::EAssetRefError::AMBIGUOUS_PROVENANCE);
    EXPECT_EQ(registryB.Snapshot(), invalidated);
    EXPECT_EQ(invalidated->Resolve(*restored).error().Code, NAssets::EAssetRefError::MISSING_SUBASSET);
}

} // namespace

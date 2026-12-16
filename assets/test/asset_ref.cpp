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
            {first, "body", "one", "mesh"},
            {first, "body", "two", "mesh"},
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

} // namespace

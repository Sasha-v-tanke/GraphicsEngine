#include "GraphicsEngine/assets/asset_registry.h"

#include <filesystem>
#include <fstream>
#include <new>
#include <utility>

#include <gtest/gtest.h>

namespace NAssets::NDetail {

thread_local bool FailAfterFirstRecord = false;

void RegistryBuildFaultHook() {
    if (FailAfterFirstRecord) {
        FailAfterFirstRecord = false;
        throw std::bad_alloc{};
    }
}

} // namespace NAssets::NDetail

namespace {

using NAssets::AssetId;
using NAssets::AssetMeta;
using NAssets::AssetRegistry;

constexpr auto FIRST_ID = "0123456789abcdef0123456789abcdef";
constexpr auto SECOND_ID = "fedcba9876543210fedcba9876543210";

TEST(AssetsRegistryFault, MidBuildExceptionPreservesPublishedSnapshot) {
    const auto root = std::filesystem::temp_directory_path() / "graphics-engine-asset-registry-fault-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    for (const auto& [name, id]: {std::pair{"first.obj", FIRST_ID}, std::pair{"second.obj", SECOND_ID}}) {
        std::ofstream(root / name) << "source";
        ASSERT_TRUE(NAssets::CreateMeta(root,
                                        name,
                                        AssetMeta{.Id = *AssetId::Parse(id),
                                                  .Importer = "obj",
                                                  .SchemaVersion = 1,
                                                  .Settings = {{"scale", "1"}}}));
    }
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    NAssets::NDetail::FailAfterFirstRecord = true;
    bool threw = false;
    try {
        const auto result = registry.Refresh(root, {{"first.obj", "mesh"}, {"second.obj", "mesh"}});
        EXPECT_TRUE(result);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    NAssets::NDetail::FailAfterFirstRecord = false;
    EXPECT_TRUE(threw);

    const auto current = registry.Snapshot();
    EXPECT_EQ(current, old);
    EXPECT_EQ(current->Version(), 1);
    EXPECT_EQ(current->Records().size(), 1);
    EXPECT_NE(current->Find(*AssetId::Parse(FIRST_ID)), nullptr);
    EXPECT_NE(current->Find("first.obj"), nullptr);
    EXPECT_EQ(current->Find(*AssetId::Parse(SECOND_ID)), nullptr);
    EXPECT_EQ(current->Find("second.obj"), nullptr);

    ASSERT_TRUE(registry.Refresh(root, {{"first.obj", "mesh"}, {"second.obj", "mesh"}}));
    EXPECT_EQ(registry.Snapshot()->Version(), 2);
    EXPECT_EQ(registry.Snapshot()->Records().size(), 2);
    std::filesystem::remove_all(root);
}

} // namespace

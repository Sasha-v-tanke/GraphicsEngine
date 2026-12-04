#include "GraphicsEngine/assets/asset_registry.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

using NAssets::AssetId;
using NAssets::AssetMeta;
using NAssets::AssetRegistry;
using NAssets::ERegistryError;
using NAssets::RegistrySource;

class RegistryFixture: public ::testing::Test {
protected:
    void SetUp() override {
        m_root = std::filesystem::temp_directory_path() / "graphics-engine-asset-registry-test";
        std::filesystem::remove_all(m_root);
        std::filesystem::create_directories(m_root / "sub");
    }

    void TearDown() override {
        std::filesystem::remove_all(m_root);
    }

    void Add(const std::filesystem::path& locator, const std::string& id, const std::string& importer = "obj") {
        std::ofstream(m_root / locator) << "source";
        ASSERT_TRUE(NAssets::CreateMeta(m_root,
                                        locator,
                                        AssetMeta{.Id = *AssetId::Parse(id),
                                                  .Importer = importer,
                                                  .SchemaVersion = 1,
                                                  .Settings = {{"scale", "1"}}}));
    }

    std::filesystem::path m_root;
};

constexpr auto FIRST_ID = "0123456789abcdef0123456789abcdef";
constexpr auto SECOND_ID = "fedcba9876543210fedcba9876543210";

TEST_F(RegistryFixture, RefreshIndexesAndReloadsImmutableRecords) {
    Add("first.obj", FIRST_ID);
    Add("sub/second.obj", SECOND_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"sub/second.obj", "mesh"}, {"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    ASSERT_EQ(old->Version(), 1);
    ASSERT_EQ(old->Records().size(), 2);
    const auto first = *AssetId::Parse(FIRST_ID);
    ASSERT_NE(old->Find(first), nullptr);
    EXPECT_EQ(old->Find(first)->Settings.at("scale"), "1");
    EXPECT_EQ(old->Find("first.obj")->Id, first);
    ASSERT_TRUE(old->FindTyped(first, "mesh"));
    EXPECT_EQ(old->FindTyped(first, "texture").error().Code, ERegistryError::INVALID_TYPE);
    EXPECT_EQ(old->Records().begin()->first, first);
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}, {"sub/second.obj", "mesh"}}));
    EXPECT_EQ(registry.Snapshot()->Version(), 2);
    EXPECT_EQ(registry.Snapshot()->Records(), old->Records());
}

TEST_F(RegistryFixture, RenameAndStaleRemovalKeepOldSnapshotStable) {
    Add("first.obj", FIRST_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    std::filesystem::rename(m_root / "first.obj", m_root / "sub/renamed.obj");
    std::filesystem::rename(NAssets::MetaPathFor(m_root / "first.obj"),
                            NAssets::MetaPathFor(m_root / "sub/renamed.obj"));
    ASSERT_TRUE(registry.Refresh(m_root, {{"sub/renamed.obj", "mesh"}}));
    EXPECT_EQ(old->Find("first.obj")->Id, *AssetId::Parse(FIRST_ID));
    EXPECT_EQ(registry.Snapshot()->Find("first.obj"), nullptr);
    EXPECT_NE(registry.Snapshot()->Find("sub/renamed.obj"), nullptr);
    ASSERT_TRUE(registry.Refresh(m_root, {}));
    EXPECT_EQ(registry.Snapshot()->Find(*AssetId::Parse(FIRST_ID)), nullptr);
}

TEST_F(RegistryFixture, RejectsDuplicateIdAndLocatorWithoutPublishing) {
    Add("first.obj", FIRST_ID);
    Add("sub/second.obj", SECOND_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    auto duplicate = registry.Refresh(m_root, {{"first.obj", "mesh"}, {"./first.obj", "mesh"}});
    ASSERT_FALSE(duplicate);
    ASSERT_EQ(duplicate.error().size(), 1);
    EXPECT_EQ(duplicate.error().front().Code, ERegistryError::DUPLICATE_LOCATOR);
    std::filesystem::remove(NAssets::MetaPathFor(m_root / "sub/second.obj"));
    std::filesystem::copy_file(NAssets::MetaPathFor(m_root / "first.obj"),
                               NAssets::MetaPathFor(m_root / "sub/second.obj"));
    duplicate = registry.Refresh(m_root, {{"sub/second.obj", "other"}, {"first.obj", "mesh"}});
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().front().Code, ERegistryError::DUPLICATE_ID);
    EXPECT_EQ(registry.Snapshot(), old);
}

TEST_F(RegistryFixture, InvalidMetadataAndSourcePreserveSnapshotAndSortDiagnostics) {
    Add("first.obj", FIRST_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    std::ofstream(m_root / "sub/bad.obj") << "source";
    std::ofstream(NAssets::MetaPathFor(m_root / "sub/bad.obj")) << "not metadata";
    const auto result = registry.Refresh(m_root, {{"sub/bad.obj", "mesh"}, {"../outside", "mesh"}, {"first.obj", ""}});
    ASSERT_FALSE(result);
    ASSERT_EQ(result.error().size(), 3);
    EXPECT_LE(result.error()[0].Locator, result.error()[1].Locator);
    EXPECT_LE(result.error()[1].Locator, result.error()[2].Locator);
    EXPECT_EQ(registry.Snapshot(), old);
}

TEST_F(RegistryFixture, DiagnosticsDoNotDependOnInputOrder) {
    Add("first.obj", FIRST_ID);
    Add("sub/second.obj", SECOND_ID);
    std::filesystem::remove(NAssets::MetaPathFor(m_root / "sub/second.obj"));
    std::filesystem::copy_file(NAssets::MetaPathFor(m_root / "first.obj"),
                               NAssets::MetaPathFor(m_root / "sub/second.obj"));
    AssetRegistry registry;
    const auto firstOrder = registry.Refresh(m_root, {{"first.obj", "mesh"}, {"sub/second.obj", "mesh"}});
    const auto secondOrder = registry.Refresh(m_root, {{"sub/second.obj", "mesh"}, {"first.obj", "mesh"}});
    ASSERT_FALSE(firstOrder);
    ASSERT_FALSE(secondOrder);
    EXPECT_EQ(firstOrder.error(), secondOrder.error());
}

TEST_F(RegistryFixture, RejectsTypeAndBoundWithoutPublishing) {
    Add("first.obj", FIRST_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    const auto badType = registry.Refresh(m_root, {{"first.obj", ""}});
    ASSERT_FALSE(badType);
    EXPECT_EQ(badType.error().front().Code, ERegistryError::INVALID_TYPE);
    std::vector<RegistrySource> tooMany(NAssets::MAX_REGISTRY_SOURCES + 1, {"first.obj", "mesh"});
    const auto limit = registry.Refresh(m_root, tooMany);
    ASSERT_FALSE(limit);
    EXPECT_EQ(limit.error().front().Code, ERegistryError::LIMIT_EXCEEDED);
    EXPECT_EQ(registry.Snapshot(), old);
}

TEST_F(RegistryFixture, RejectsEmbeddedNullBeforeFilesystemAccess) {
    Add("first.obj", FIRST_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    const std::string badLocator("first.obj\0suffix", 16);
    const auto result = registry.Refresh(m_root, {{badLocator, "mesh"}});
    ASSERT_FALSE(result);
    ASSERT_EQ(result.error().size(), 1);
    EXPECT_EQ(result.error().front().Code, ERegistryError::INVALID_SOURCE);
    EXPECT_EQ(registry.Snapshot(), old);
}

TEST_F(RegistryFixture, RejectsNoncanonicalSidecarFilename) {
    Add("first.obj", FIRST_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    std::filesystem::rename(NAssets::MetaPathFor(m_root / "first.obj"), m_root / "first.obj.META");
    const auto result = registry.Refresh(m_root, {{"first.obj", "mesh"}});
    ASSERT_FALSE(result);
    ASSERT_EQ(result.error().size(), 1);
    EXPECT_EQ(result.error().front().Code, ERegistryError::INVALID_METADATA);
    EXPECT_EQ(registry.Snapshot(), old);
}

TEST_F(RegistryFixture, DirectoryScanBoundPreservesPublishedSnapshot) {
    Add("first.obj", FIRST_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    const auto old = registry.Snapshot();
    for (std::size_t index = 0; index < NAssets::MAX_REGISTRY_SCAN_ENTRIES; ++index)
        std::ofstream(m_root / ("unrelated-" + std::to_string(index))) << "source";
    const auto result = registry.Refresh(m_root, {{"first.obj", "mesh"}});
    ASSERT_FALSE(result);
    ASSERT_EQ(result.error().size(), 1);
    EXPECT_EQ(result.error().front().Code, ERegistryError::LIMIT_EXCEEDED);
    EXPECT_EQ(registry.Snapshot(), old);
    EXPECT_EQ(registry.Snapshot()->Version(), 1);
    EXPECT_NE(registry.Snapshot()->Find("first.obj"), nullptr);
}

TEST_F(RegistryFixture, ReadersObserveWholeVersionsDuringRefresh) {
    Add("first.obj", FIRST_ID);
    Add("sub/second.obj", SECOND_ID);
    AssetRegistry registry;
    ASSERT_TRUE(registry.Refresh(m_root, {{"first.obj", "mesh"}}));
    std::atomic<bool> stop = false;
    std::atomic<bool> broken = false;
    std::thread reader([&] {
        while (!stop.load()) {
            const auto view = registry.Snapshot();
            if ((view->Records().size() == 1 && view->Find("sub/second.obj") != nullptr) ||
                (view->Records().size() == 2 && view->Find("sub/second.obj") == nullptr))
                broken.store(true);
        }
    });
    for (int iteration = 0; iteration < 100; ++iteration) {
        const auto result = iteration % 2 == 0
                                  ? registry.Refresh(m_root, {{"first.obj", "mesh"}, {"sub/second.obj", "mesh"}})
                                  : registry.Refresh(m_root, {{"first.obj", "mesh"}});
        if (!result)
            broken.store(true);
    }
    stop.store(true);
    reader.join();
    EXPECT_FALSE(broken.load());
}

} // namespace

#include "../source_fingerprint.h"
#include "GraphicsEngine/assets/asset_registry.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <sys/stat.h>

namespace {

using NAssets::AssetChange;
using NAssets::AssetId;
using NAssets::AssetMeta;
using NAssets::AssetMount;
using NAssets::AssetRegistry;
using NAssets::EAssetChange;
using NAssets::ERegistryError;
using NAssets::RegistryDiagnostic;

constexpr std::string_view FIRST_ID = "0123456789abcdef0123456789abcdef";
constexpr std::string_view SECOND_ID = "fedcba9876543210fedcba9876543210";
constexpr std::string_view THIRD_ID = "11111111111111111111111111111111";

std::string ResolveMesh(std::string_view, const AssetMeta&) {
    return "mesh";
}

class DiscoveryFixture: public ::testing::Test {
protected:
    void SetUp() override {
        std::string pattern = (std::filesystem::temp_directory_path() / "ge-asset-discovery-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        m_fixture = pattern;
        m_mounts = {{{"main", m_fixture / "source"}, {"extra", m_fixture / "extra"}}};
        std::filesystem::create_directory(m_mounts[0].Directory);
        std::filesystem::create_directory(m_mounts[1].Directory);
    }

    void TearDown() override {
        if (!m_fixture.empty()) {
            std::filesystem::remove_all(m_fixture);
        }
    }

    static void Add(const AssetMount& mount, const std::filesystem::path& relative, std::string_view id) {
        const std::filesystem::path source = mount.Directory / relative;
        std::filesystem::create_directories(source.parent_path());
        std::ofstream(source) << "source";
        ASSERT_TRUE(NAssets::CreateMeta(mount.Directory,
                                        relative,
                                        {.Id = *AssetId::Parse(id), .Importer = "obj", .Settings = {}}));
    }

    std::filesystem::path m_fixture;
    std::array<AssetMount, 2> m_mounts;
    AssetRegistry m_registry;
};

TEST_F(DiscoveryFixture, TwoRootsProduceCanonicalUnicodeLocatorsInStableOrder) {
    Add(m_mounts[0], "meshes/a", FIRST_ID);
    Add(m_mounts[0], "meshes/a-1.obj", SECOND_ID);
    Add(m_mounts[1], std::filesystem::path(u8"meshes/лошадь.obj"), THIRD_ID);
    std::ofstream(m_mounts[1].Directory / "untracked.obj") << "source without metadata";

    std::vector<std::string> resolved;
    const auto resolve = [&resolved](std::string_view locator, const AssetMeta& meta) {
        resolved.emplace_back(locator);
        EXPECT_EQ(meta.Importer, "obj");
        return "mesh";
    };
    const std::vector<std::string> ordered{"extra:meshes/лошадь.obj", "main:meshes/a", "main:meshes/a-1.obj"};
    const auto first = m_registry.RefreshDiscovered(m_mounts, resolve);
    ASSERT_TRUE(first);
    ASSERT_EQ(first->Changes.size(), ordered.size());
    for (std::size_t index = 0; index < ordered.size(); ++index) {
        EXPECT_EQ(first->Changes[index].Kind, EAssetChange::ADDED);
        EXPECT_EQ(first->Changes[index].Locator, ordered[index]);
    }
    EXPECT_EQ(resolved, ordered);
    const auto snapshot = m_registry.Snapshot();
    ASSERT_NE(snapshot->Find("main:meshes/a"), nullptr);
    EXPECT_EQ(snapshot->Find("main:meshes/a")->Id, *AssetId::Parse(FIRST_ID));
    ASSERT_NE(snapshot->Find("extra:meshes/лошадь.obj"), nullptr);
    EXPECT_EQ(snapshot->Find("extra:meshes/лошадь.obj")->Id, *AssetId::Parse(THIRD_ID));
    EXPECT_EQ(snapshot->Find("extra:untracked.obj"), nullptr);
    EXPECT_EQ(snapshot->Find((m_mounts[0].Directory / "meshes/a").string()), nullptr);

    resolved.clear();
    const std::array reversed{m_mounts[1], m_mounts[0]};
    const auto second = m_registry.RefreshDiscovered(reversed, resolve);
    ASSERT_TRUE(second);
    EXPECT_TRUE(second->Changes.empty());
    EXPECT_EQ(resolved, ordered);
    EXPECT_EQ(m_registry.Snapshot(), snapshot);
}

TEST_F(DiscoveryFixture, DeltasTrackCrossRootMovesSourceEditsAndRemovals) {
    const AssetMount& first = m_mounts[0];
    const AssetMount& second = m_mounts[1];
    Add(first, "old.obj", FIRST_ID);
    Add(first, "edited.obj", SECOND_ID);
    Add(second, "deleted.obj", THIRD_ID);
    ASSERT_TRUE(m_registry.RefreshDiscovered(m_mounts, ResolveMesh));
    const auto oldSnapshot = m_registry.Snapshot();

    const std::filesystem::path old = first.Directory / "old.obj";
    const std::filesystem::path moved = second.Directory / "renamed.obj";
    std::filesystem::rename(old, moved);
    std::filesystem::rename(NAssets::MetaPathFor(old), NAssets::MetaPathFor(moved));
    std::filesystem::remove(second.Directory / "deleted.obj");
    std::filesystem::remove(NAssets::MetaPathFor(second.Directory / "deleted.obj"));
    const std::filesystem::path edited = first.Directory / "edited.obj";
    const std::filesystem::file_time_type oldTime = std::filesystem::last_write_time(edited);
    std::ofstream(edited) << "update";
    std::filesystem::last_write_time(edited, oldTime + std::chrono::seconds(2));

    const auto refresh = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(refresh);
    const std::vector<AssetChange> expected{
            {EAssetChange::REMOVED, *AssetId::Parse(THIRD_ID), "extra:deleted.obj", {}},
            {EAssetChange::MOVED, *AssetId::Parse(FIRST_ID), "extra:renamed.obj", "main:old.obj"},
            {EAssetChange::MODIFIED, *AssetId::Parse(SECOND_ID), "main:edited.obj", {}},
    };
    EXPECT_EQ(refresh->Changes, expected);
    const auto snapshot = m_registry.Snapshot();
    EXPECT_EQ(snapshot->Version(), oldSnapshot->Version() + 1);
    EXPECT_EQ(snapshot->Find("main:old.obj"), nullptr);
    ASSERT_NE(snapshot->Find("extra:renamed.obj"), nullptr);
    EXPECT_EQ(snapshot->Find("extra:renamed.obj")->Id, *AssetId::Parse(FIRST_ID));
    EXPECT_NE(oldSnapshot->Find("main:old.obj"), nullptr);
    EXPECT_NE(oldSnapshot->Find("extra:deleted.obj"), nullptr);

    std::ofstream(NAssets::MetaPathFor(edited), std::ios::app) << "setting.scale=2\n";
    const auto metadataEdit = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(metadataEdit);
    EXPECT_EQ(metadataEdit->Changes, std::vector<AssetChange>{expected.back()});
    EXPECT_EQ(m_registry.Snapshot()->Find("main:edited.obj")->Settings.at("scale"), "2");
}

TEST_F(DiscoveryFixture, RejectsUnicodeAndAsciiCaseCollisionsAndPreservesSnapshot) {
    const AssetMount& mount = m_mounts[0];
    Add(mount, "Box.obj", FIRST_ID);
    ASSERT_TRUE(m_registry.RefreshDiscovered(m_mounts, ResolveMesh));
    const auto snapshot = m_registry.Snapshot();

    const std::array duplicateMounts{mount, AssetMount{"MAIN", m_mounts[1].Directory}};
    const auto duplicate = m_registry.RefreshDiscovered(duplicateMounts, ResolveMesh);
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().front().Code, ERegistryError::CASE_COLLISION);

    std::filesystem::create_directory(mount.Directory / std::filesystem::path(u8"Straße"));
    const std::filesystem::path unicodeAlternate = mount.Directory / "STRASSE";
    if (std::filesystem::exists(unicodeAlternate)) {
        GTEST_SKIP() << "fixture filesystem merges Unicode case-folded names";
    }
    std::filesystem::create_directory(unicodeAlternate);
    if (!std::filesystem::exists(mount.Directory / "box.obj")) {
        std::ofstream(mount.Directory / "box.obj") << "case-only alternate";
    }
    const auto refresh = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_FALSE(refresh);
    EXPECT_EQ(refresh.error().front().Code, ERegistryError::CASE_COLLISION);
    EXPECT_EQ(refresh.error().front().Locator, "main:Straße");
    if (std::filesystem::equivalent(mount.Directory / "Box.obj", mount.Directory / "box.obj")) {
        EXPECT_EQ(refresh.error().size(), 1);
    } else {
        ASSERT_EQ(refresh.error().size(), 2);
        EXPECT_EQ(refresh.error()[1].Locator, "main:box.obj");
        EXPECT_EQ(refresh.error()[1].Code, ERegistryError::CASE_COLLISION);
    }
    EXPECT_EQ(m_registry.Snapshot(), snapshot);
}

TEST_F(DiscoveryFixture, RejectsCyclesNonRegularEntriesAndInvalidNames) {
    Add(m_mounts[0], "first.obj", FIRST_ID);
    ASSERT_TRUE(m_registry.RefreshDiscovered(m_mounts, ResolveMesh));
    const auto snapshot = m_registry.Snapshot();
    const std::filesystem::path root = m_mounts[1].Directory;
    std::filesystem::create_directory_symlink(root, root / "cycle");
    std::filesystem::create_directory_symlink(m_mounts[0].Directory, root / "escape");
    ASSERT_EQ(::mkfifo((root / "fifo").c_str(), 0600), 0);
    std::ofstream(root / "invalid:name") << "invalid path component";

    const auto result = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_FALSE(result);
    const std::vector<RegistryDiagnostic> expected{
            {ERegistryError::INVALID_SOURCE, "extra:", "invalid directory entry name"},
            {ERegistryError::INVALID_SOURCE, "extra:cycle", "symlinks are forbidden in asset mounts"},
            {ERegistryError::INVALID_SOURCE, "extra:escape", "symlinks are forbidden in asset mounts"},
            {ERegistryError::INVALID_SOURCE, "extra:fifo", "expected unaliased regular file or ordinary directory"},
    };
    EXPECT_EQ(result.error(), expected);
    EXPECT_EQ(m_registry.Snapshot(), snapshot);
}

TEST_F(DiscoveryFixture, ReportsOrphansAndRejectsTheirDuplicateIdentitiesAcrossRoots) {
    Add(m_mounts[1], "orphan.obj", FIRST_ID);
    std::filesystem::remove(m_mounts[1].Directory / "orphan.obj");
    Add(m_mounts[0], "source.obj", SECOND_ID);
    const auto result = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(result);
    ASSERT_EQ(result->Orphans.size(), 1);
    EXPECT_EQ(result->Orphans.front().Code, ERegistryError::ORPHAN_METADATA);
    EXPECT_EQ(result->Orphans.front().Locator, "extra:orphan.obj.meta");
    const auto snapshot = m_registry.Snapshot();
    EXPECT_EQ(snapshot->Find(*AssetId::Parse(FIRST_ID)), nullptr);

    Add(m_mounts[0], "duplicate.obj", FIRST_ID);
    const auto duplicate = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_FALSE(duplicate);
    ASSERT_EQ(duplicate.error().size(), 2);
    EXPECT_EQ(duplicate.error()[1].Code, ERegistryError::DUPLICATE_ID);
    EXPECT_EQ(m_registry.Snapshot(), snapshot);
}

TEST_F(DiscoveryFixture, FingerprintsSourceBeyondFirstBufferDespiteMatchingSizeAndWriteTime) {
    const AssetMount& mount = m_mounts[0];
    Add(mount, "mesh.obj", FIRST_ID);
    const std::filesystem::path path = mount.Directory / "mesh.obj";
    std::string bytes(2 * 64 * 1024 + 57, 'a');
    std::ofstream(path, std::ios::binary) << bytes;
    const std::uintmax_t originalSize = std::filesystem::file_size(path);
    const std::filesystem::file_time_type originalTime = std::filesystem::last_write_time(path);
    ASSERT_TRUE(m_registry.RefreshDiscovered(m_mounts, ResolveMesh));
    const auto snapshot = m_registry.Snapshot();

    bytes.back() = 'b';
    const std::filesystem::path replacement = mount.Directory / "replacement";
    std::ofstream(replacement, std::ios::binary) << bytes;
    std::filesystem::last_write_time(replacement, originalTime);
    std::filesystem::rename(replacement, path);
    ASSERT_EQ(std::filesystem::file_size(path), originalSize);
    ASSERT_EQ(std::filesystem::last_write_time(path), originalTime);

    const auto changed = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(changed);
    const std::vector<AssetChange> expected{{EAssetChange::MODIFIED, *AssetId::Parse(FIRST_ID), "main:mesh.obj", {}}};
    EXPECT_EQ(changed->Changes, expected);
    const auto current = m_registry.Snapshot();
    EXPECT_EQ(current->Version(), snapshot->Version() + 1);

    std::filesystem::last_write_time(path, originalTime + std::chrono::seconds(10));
    const auto timestampOnly = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(timestampOnly);
    EXPECT_TRUE(timestampOnly->Changes.empty());
    EXPECT_EQ(m_registry.Snapshot(), current);
}

TEST_F(DiscoveryFixture, FingerprintMatchesSha256Vectors) {
    const std::filesystem::path path = m_mounts[0].Directory / "bytes";
    const auto check = [&path](const std::string& bytes, const NAssets::NDetail::SourceFingerprint& expected) {
        std::ofstream(path, std::ios::binary) << bytes;
        const auto fingerprint = NAssets::NDetail::FingerprintSource(path, bytes.size());
        ASSERT_TRUE(fingerprint);
        EXPECT_EQ(*fingerprint, expected);
    };
    check("", {0xE3B0C442, 0x98FC1C14, 0x9AFBF4C8, 0x996FB924, 0x27AE41E4, 0x649B934C, 0xA495991B, 0x7852B855});
    check("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
          {0x248D6A61, 0xD20638B8, 0xE5C02693, 0x0C3E6039, 0xA33CE459, 0x64FF2167, 0xF6ECEDD4, 0x19DB06C1});
    check(std::string(64 * 1024 + 57, 'a'),
          {0x1AD8D120, 0xB5C07C3B, 0xA24FAD18, 0x61A27F49, 0xB15DDF01, 0xFDFBAEC5, 0xB4E94946, 0xABFADCDA});
}

TEST_F(DiscoveryFixture, FingerprintBudgetsFailWithoutPublishing) {
    Add(m_mounts[0], "first.obj", FIRST_ID);
    Add(m_mounts[1], "second.obj", SECOND_ID);
    ASSERT_TRUE(m_registry.RefreshDiscovered(m_mounts, ResolveMesh, {.MaxFileBytes = 6, .MaxTotalBytes = 12}));
    const auto snapshot = m_registry.Snapshot();

    const auto fileLimit =
            m_registry.RefreshDiscovered(m_mounts, ResolveMesh, {.MaxFileBytes = 5, .MaxTotalBytes = 12});
    ASSERT_FALSE(fileLimit);
    const std::vector<RegistryDiagnostic> expectedFile{
            {ERegistryError::LIMIT_EXCEEDED, "extra:second.obj", "source fingerprint file byte limit exceeded"}};
    EXPECT_EQ(fileLimit.error(), expectedFile);
    EXPECT_EQ(m_registry.Snapshot(), snapshot);

    const auto totalLimit =
            m_registry.RefreshDiscovered(m_mounts, ResolveMesh, {.MaxFileBytes = 6, .MaxTotalBytes = 11});
    ASSERT_FALSE(totalLimit);
    const std::vector<RegistryDiagnostic> expectedTotal{
            {ERegistryError::LIMIT_EXCEEDED, "main:first.obj", "discovery fingerprint total byte limit exceeded"}};
    EXPECT_EQ(totalLimit.error(), expectedTotal);
    EXPECT_EQ(m_registry.Snapshot(), snapshot);
}

TEST_F(DiscoveryFixture, ResolverFailureAfterStagingAChangePreservesPublishedSnapshot) {
    Add(m_mounts[0], "a.obj", FIRST_ID);
    Add(m_mounts[0], "b.obj", SECOND_ID);
    ASSERT_TRUE(m_registry.RefreshDiscovered(m_mounts, ResolveMesh));
    const auto snapshot = m_registry.Snapshot();
    std::ofstream(m_mounts[0].Directory / "a.obj") << "edited";

    const auto invalidType = m_registry.RefreshDiscovered(m_mounts, [](std::string_view locator, const AssetMeta&) {
        return locator == "main:b.obj" ? "" : "mesh";
    });
    ASSERT_FALSE(invalidType);
    ASSERT_EQ(invalidType.error().size(), 1);
    EXPECT_EQ(invalidType.error().front().Code, ERegistryError::INVALID_TYPE);
    EXPECT_EQ(invalidType.error().front().Locator, "main:b.obj");
    EXPECT_EQ(m_registry.Snapshot(), snapshot);

    const auto throwingResolver = [](std::string_view locator, const AssetMeta&) {
        if (locator == "main:b.obj") {
            throw std::runtime_error("type resolver failed");
        }
        return "mesh";
    };
    EXPECT_THROW(EXPECT_FALSE(m_registry.RefreshDiscovered(m_mounts, throwingResolver)), std::runtime_error);
    EXPECT_EQ(m_registry.Snapshot(), snapshot);

    const auto retried = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(retried);
    const std::vector<AssetChange> expected{{EAssetChange::MODIFIED, *AssetId::Parse(FIRST_ID), "main:a.obj", {}}};
    EXPECT_EQ(retried->Changes, expected);
}

TEST_F(DiscoveryFixture, DiscoversSidecarsForNamesAcceptedByCreationAndLegacyRefresh) {
    const AssetMount& mount = m_mounts[0];
    const std::string createdName = "catalog.meta.tmp.archive/.asset-meta.lock/material.META.TMP.obj";
    const std::string legacyName = "renamed.meta.tmp.1.2";
    Add(mount, createdName, FIRST_ID);
    Add(mount, "ordinary.obj", SECOND_ID);
    const std::filesystem::path original = mount.Directory / "ordinary.obj";
    const std::filesystem::path renamed = mount.Directory / legacyName;
    std::filesystem::rename(original, renamed);
    std::filesystem::rename(NAssets::MetaPathFor(original), NAssets::MetaPathFor(renamed));
    std::ofstream(mount.Directory / "abandoned.obj.meta.tmp.1.3") << "unfinished metadata";
    ASSERT_TRUE(m_registry.Refresh(mount.Directory, {{createdName, "mesh"}, {legacyName, "mesh"}}));
    ASSERT_EQ(m_registry.Snapshot()->Records().size(), 2);

    const auto discovered = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(discovered);
    EXPECT_TRUE(discovered->Orphans.empty());
    const auto snapshot = m_registry.Snapshot();
    const auto createdLocator = NAssets::MakeAssetLocator(mount.Name, createdName);
    const auto legacyLocator = NAssets::MakeAssetLocator(mount.Name, legacyName);
    ASSERT_TRUE(createdLocator);
    ASSERT_TRUE(legacyLocator);
    ASSERT_NE(snapshot->Find(*createdLocator), nullptr);
    ASSERT_NE(snapshot->Find(*legacyLocator), nullptr);
    EXPECT_EQ(snapshot->Find(*createdLocator)->Id, *AssetId::Parse(FIRST_ID));
    EXPECT_EQ(snapshot->Find(*legacyLocator)->Id, *AssetId::Parse(SECOND_ID));

    std::filesystem::remove(renamed);
    const auto orphaned = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_TRUE(orphaned);
    ASSERT_EQ(orphaned->Orphans.size(), 1);
    EXPECT_EQ(orphaned->Orphans.front().Locator, "main:renamed.meta.tmp.1.2.meta");
    const auto beforeDuplicate = m_registry.Snapshot();
    Add(m_mounts[1], "duplicate.obj", SECOND_ID);
    const auto duplicate = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_FALSE(duplicate);
    ASSERT_EQ(duplicate.error().size(), 2);
    EXPECT_EQ(duplicate.error()[0].Code, ERegistryError::DUPLICATE_ID);
    EXPECT_EQ(duplicate.error()[1].Code, ERegistryError::ORPHAN_METADATA);
    EXPECT_EQ(m_registry.Snapshot(), beforeDuplicate);
}

TEST_F(DiscoveryFixture, RejectsOverlappingMountsAndExcessDepth) {
    const std::filesystem::path nested = m_mounts[0].Directory / "nested";
    std::filesystem::create_directory(nested);
    const std::array overlap{m_mounts[0], AssetMount{"nested", nested}};
    const auto rejected = m_registry.RefreshDiscovered(overlap, ResolveMesh);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().front().Code, ERegistryError::INVALID_ROOT);

    std::filesystem::path deep = m_mounts[0].Directory;
    for (std::size_t index = 0; index <= NAssets::MaxMetaScanDepth; ++index) {
        deep /= "deep";
    }
    std::filesystem::create_directories(deep);
    const auto tooDeep = m_registry.RefreshDiscovered(m_mounts, ResolveMesh);
    ASSERT_FALSE(tooDeep);
    EXPECT_EQ(tooDeep.error().front().Code, ERegistryError::LIMIT_EXCEEDED);
    EXPECT_EQ(m_registry.Snapshot()->Version(), 0);
}

TEST(AssetDiscovery, RejectsNoncanonicalRelativeLocatorInputs) {
    for (std::string_view relative: {"", "/x", "a/../b", "../x", "a/./b", "a//b", "a/", "C:/x", "a\\b"}) {
        const auto locator = NAssets::MakeAssetLocator("assets", relative);
        ASSERT_FALSE(locator) << relative;
        EXPECT_EQ(locator.error().Code, ERegistryError::INVALID_SOURCE);
    }
    EXPECT_FALSE(NAssets::MakeAssetLocator("assets", std::string_view("a\0b", 3)));
    EXPECT_FALSE(NAssets::MakeAssetLocator("assets", std::string(1, static_cast<char>(0xFF))));
    EXPECT_FALSE(NAssets::MakeAssetLocator("../mount", "x"));
    const auto valid = NAssets::MakeAssetLocator("assets", "mesh/雪.obj");
    ASSERT_TRUE(valid);
    EXPECT_EQ(*valid, "assets:mesh/雪.obj");
}

} // namespace

#include "GraphicsEngine/assets/dependency_graph.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using NAssets::AssetId;
using NAssets::AssetMeta;
using NAssets::AssetRegistry;
using NAssets::DependencyEdge;
using NAssets::DependencyGraph;
using NAssets::EDependencyError;
using NAssets::EDependencyOrigin;
using NAssets::EDependencyPolicy;

class DependencyFixture: public ::testing::Test {
protected:
    void SetUp() override {
        m_root = std::filesystem::temp_directory_path() / "graphics-engine-dependency-test";
        std::filesystem::remove_all(m_root);
        std::filesystem::create_directories(m_root);
    }

    void TearDown() override {
        std::filesystem::remove_all(m_root);
    }

    AssetId Add(char digit, const std::string& locator, const std::string& type = "mesh") {
        const AssetId id = *AssetId::Parse(std::string(32, digit));
        std::ofstream(m_root / locator) << "source";
        EXPECT_TRUE(NAssets::CreateMeta(m_root,
                                        locator,
                                        AssetMeta{.Id = id, .Importer = "obj", .SchemaVersion = 1, .Settings = {}}));
        m_sources.push_back({locator, type});
        return id;
    }

    std::shared_ptr<const NAssets::RegistrySnapshot> Refresh() {
        EXPECT_TRUE(m_registry.Refresh(m_root, m_sources));
        return m_registry.Snapshot();
    }

    static DependencyEdge Edge(AssetId source,
                               AssetId target,
                               EDependencyPolicy policy = EDependencyPolicy::HARD,
                               const std::string& type = "mesh",
                               std::uint32_t schema = 1) {
        return DependencyEdge{.Source = source,
                              .Target = target,
                              .SubassetKey = std::nullopt,
                              .Type = type,
                              .SchemaVersion = schema,
                              .Policy = policy,
                              .Origin = EDependencyOrigin::IMPORTER,
                              .Provenance = "reference"};
    }

    std::filesystem::path m_root;
    std::vector<NAssets::RegistrySource> m_sources;
    AssetRegistry m_registry;
};

TEST_F(DependencyFixture, DiamondHasStableOrderAndNoDuplicateAffectedNodes) {
    const AssetId a = Add('1', "a.obj");
    const AssetId b = Add('2', "b.obj");
    const AssetId c = Add('3', "c.obj");
    const AssetId d = Add('4', "d.obj");
    const auto registry = Refresh();
    DependencyGraph graph;
    const std::vector edges{Edge(a, b), Edge(a, c), Edge(b, d), Edge(c, d), Edge(a, b)};
    ASSERT_TRUE(graph.Update(registry, edges));
    const auto first = graph.Snapshot();
    EXPECT_EQ(first->Edges().size(), 4);
    EXPECT_EQ(first->TopologicalOrder(), (std::vector{d, b, c, a}));
    const std::vector changed{d};
    const auto affected = graph.Update(registry, edges, changed);
    ASSERT_TRUE(affected);
    EXPECT_EQ(*affected, (std::vector{a, b, c, d}));
    const std::vector reversed(edges.rbegin(), edges.rend());
    ASSERT_TRUE(graph.Update(registry, reversed));
    EXPECT_EQ(graph.Snapshot()->TopologicalOrder(), first->TopologicalOrder());
    EXPECT_TRUE(graph.Update(registry, reversed)->empty());
}

TEST_F(DependencyFixture, HardCycleAndMissingHardRollback) {
    const AssetId a = Add('1', "a.obj");
    const AssetId b = Add('2', "b.obj");
    const AssetId missing = *AssetId::Parse(std::string(32, 'f'));
    const auto registry = Refresh();
    DependencyGraph graph;
    ASSERT_TRUE(graph.Update(registry, std::vector{Edge(a, b)}));
    const auto old = graph.Snapshot();
    const auto cycle = graph.Update(registry, std::vector{Edge(a, b), Edge(b, a)});
    ASSERT_FALSE(cycle);
    EXPECT_EQ(cycle.error().front().Code, EDependencyError::HARD_CYCLE);
    const auto hard = graph.Update(registry, std::vector{Edge(a, missing)});
    ASSERT_FALSE(hard);
    EXPECT_EQ(hard.error().front().Code, EDependencyError::MISSING_HARD);
    EXPECT_EQ(graph.Snapshot(), old);
}

TEST_F(DependencyFixture, CycleDiagnosticNamesCycleMemberNotDependent) {
    const AssetId dependent = Add('1', "dependent.obj");
    const AssetId b = Add('2', "b.obj");
    const AssetId c = Add('3', "c.obj");
    DependencyGraph graph;
    const auto result = graph.Update(Refresh(), std::vector{Edge(dependent, b), Edge(b, c), Edge(c, b)});
    ASSERT_FALSE(result);
    ASSERT_EQ(result.error().size(), 1);
    EXPECT_EQ(result.error().front().Code, EDependencyError::HARD_CYCLE);
    EXPECT_EQ(result.error().front().Source, b);
}

TEST_F(DependencyFixture, SoftAndOptionalMissingStayAsUnresolvedReferences) {
    const AssetId a = Add('1', "a.obj");
    const AssetId missing = *AssetId::Parse(std::string(32, 'f'));
    DependencyGraph graph;
    const std::vector edges{Edge(a, missing, EDependencyPolicy::OPTIONAL), Edge(a, missing, EDependencyPolicy::SOFT)};
    ASSERT_TRUE(graph.Update(Refresh(), edges));
    const auto snapshot = graph.Snapshot();
    EXPECT_EQ(snapshot->Edges().size(), 2);
    ASSERT_EQ(snapshot->Unresolved().size(), 2);
    EXPECT_EQ(snapshot->Unresolved()[0].Code, EDependencyError::MISSING_SOFT);
    EXPECT_EQ(snapshot->Unresolved()[1].Code, EDependencyError::MISSING_OPTIONAL);
}

TEST_F(DependencyFixture, ReimportChangedEdgeAffectsOnlyHardDependents) {
    const AssetId a = Add('1', "package_a.obj");
    const AssetId b = Add('2', "package_b.obj");
    const AssetId c = Add('3', "package_c.obj");
    const AssetId d = Add('4', "package_d.obj");
    const auto registry = Refresh();
    DependencyGraph graph;
    ASSERT_TRUE(graph.Update(registry, std::vector{Edge(a, b), Edge(c, d)}));
    const auto affected = graph.Update(registry, std::vector{Edge(a, c), Edge(c, d)});
    ASSERT_TRUE(affected);
    EXPECT_EQ(*affected, (std::vector{a}));
    const std::vector changed{d};
    const auto propagated = graph.Update(registry, std::vector{Edge(a, c), Edge(c, d)}, changed);
    ASSERT_TRUE(propagated);
    EXPECT_EQ(*propagated, (std::vector{a, c, d}));
}

TEST_F(DependencyFixture, TypeAndSchemaMismatchRollbackBeforePublication) {
    const AssetId a = Add('1', "a.obj");
    const AssetId b = Add('2', "b.obj", "texture");
    const auto registry = Refresh();
    DependencyGraph graph;
    ASSERT_TRUE(graph.Update(registry, {}));
    const auto old = graph.Snapshot();
    const auto type = graph.Update(registry, std::vector{Edge(a, b)});
    ASSERT_FALSE(type);
    EXPECT_EQ(type.error().front().Code, EDependencyError::TYPE_MISMATCH);
    const auto schema = graph.Update(registry, std::vector{Edge(a, b, EDependencyPolicy::OPTIONAL, "texture", 2)});
    ASSERT_FALSE(schema);
    EXPECT_EQ(schema.error().front().Code, EDependencyError::SCHEMA_MISMATCH);
    EXPECT_EQ(graph.Snapshot(), old);
}

TEST_F(DependencyFixture, CrossPackageIdentityAndSnapshotLifetime) {
    const AssetId a = *AssetId::Parse(std::string(32, '1'));
    const AssetId b = *AssetId::Parse(std::string(32, '2'));
    for (const std::string& package: {"left", "right"}) {
        const std::filesystem::path root = m_root / package;
        std::filesystem::create_directories(root);
        std::ofstream(root / "asset.obj") << "source";
        const AssetId id = package == "left" ? a : b;
        ASSERT_TRUE(NAssets::CreateMeta(root,
                                        "asset.obj",
                                        AssetMeta{.Id = id, .Importer = "obj", .SchemaVersion = 1, .Settings = {}}));
    }
    const std::vector mounts{NAssets::AssetMount{"left", m_root / "left"},
                             NAssets::AssetMount{"right", m_root / "right"}};
    ASSERT_TRUE(m_registry.RefreshDiscovered(mounts,
                                             [](std::string_view, const AssetMeta&) { return std::string("mesh"); }));
    DependencyGraph graph;
    ASSERT_TRUE(graph.Update(m_registry.Snapshot(), std::vector{Edge(a, b)}));
    const auto old = graph.Snapshot();
    ASSERT_EQ(old->TopologicalOrder(), (std::vector{b, a}));
    ASSERT_NE(old->Registry()->Find("right:asset.obj"), nullptr);
    ASSERT_TRUE(m_registry.RefreshDiscovered(std::span<const NAssets::AssetMount>{},
                                             [](std::string_view, const AssetMeta&) { return std::string("mesh"); }));
    ASSERT_TRUE(graph.Update(m_registry.Snapshot(), {}));
    EXPECT_EQ(old->TopologicalOrder(), (std::vector{b, a}));
    EXPECT_NE(old->Registry()->Find(b), nullptr);
    EXPECT_EQ(graph.Snapshot()->Registry()->Find(b), nullptr);
}

TEST_F(DependencyFixture, StableSubassetKeyIsValidatedBeforePublication) {
    const AssetId a = Add('1', "a.obj");
    const AssetId b = Add('2', "b.obj");
    Refresh();
    const std::vector subassets{NAssets::SubassetRecord{b, "body", "mesh_body", "mesh"}};
    ASSERT_TRUE(m_registry.PublishSubassets(subassets));
    DependencyGraph graph;
    DependencyEdge edge = Edge(a, b);
    edge.SubassetKey = "body";
    ASSERT_TRUE(graph.Update(m_registry.Snapshot(), std::vector{edge}));
    const auto old = graph.Snapshot();
    edge.SubassetKey = "missing";
    const auto result = graph.Update(m_registry.Snapshot(), std::vector{edge});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().front().Code, EDependencyError::MISSING_HARD);
    EXPECT_EQ(graph.Snapshot(), old);
}

TEST_F(DependencyFixture, OversizedBorrowedProvenanceIsRejectedBeforeStaging) {
    const AssetId a = Add('1', "a.obj");
    const AssetId b = Add('2', "b.obj");
    DependencyGraph graph;
    ASSERT_TRUE(graph.Update(Refresh(), {}));
    const auto old = graph.Snapshot();
    DependencyEdge edge = Edge(a, b);
    edge.Provenance = std::string(1024 * 1024, 'x');
    const auto result = graph.Update(m_registry.Snapshot(), std::vector{edge});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().front().Code, EDependencyError::INVALID_EDGE);
    EXPECT_TRUE(result.error().front().Provenance.empty());
    EXPECT_EQ(graph.Snapshot(), old);
}

} // namespace

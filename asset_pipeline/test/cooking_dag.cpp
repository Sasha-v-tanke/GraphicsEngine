#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <iostream>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <GraphicsEngine/asset_pipeline/cooking_dag.h>

namespace {

void Check(bool condition,
           std::string_view expression,
           const std::source_location& location = std::source_location::current()) {
    if (!condition) {
        std::cerr << "GraphicsEngineCookingDagTests failed at line " << location.line() << ": " << expression
                  << std::endl;
        std::abort();
    }
}

#define GRAPHICS_ENGINE_CHECK(condition) Check((condition), #condition)

NAssetPipeline::CookNode MakeNode(std::string id,
                                  std::vector<std::string> inputs,
                                  std::string source,
                                  std::string tool,
                                  std::size_t version,
                                  int value,
                                  std::vector<std::string>& log,
                                  std::string settings = "settings-v1") {
    NAssetPipeline::CookNode node;
    node.Id = std::move(id);
    node.Inputs = std::move(inputs);
    node.SourceFingerprint = std::move(source);
    node.SettingsFingerprint = std::move(settings);
    node.Tool = std::move(tool);
    node.ToolVersion = static_cast<std::uint32_t>(version);
    node.Run = [&log, value](std::span<const NAssetPipeline::CookArtifact> dependencies) {
        log.push_back(std::to_string(value));
        std::vector<std::byte> bytes;
        for (const NAssetPipeline::CookArtifact& dependency: dependencies) {
            bytes.insert(bytes.end(), dependency.Bytes.begin(), dependency.Bytes.end());
        }
        bytes.push_back(static_cast<std::byte>(value));
        return std::expected<std::vector<std::byte>, std::string>{std::move(bytes)};
    };
    return node;
}

} // namespace

int main() {
    using NAssetPipeline::CookingGraph;
    using NAssetPipeline::ECookError;

    std::vector<std::string> log;
    CookingGraph graph;
    GRAPHICS_ENGINE_CHECK(graph.AddNode(MakeNode("source-a", {}, "content-a", "importer", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(graph.AddNode(MakeNode("source-b", {}, "content-b", "importer", 1, 2, log)).has_value());
    GRAPHICS_ENGINE_CHECK(
            graph.AddNode(MakeNode("left", {"source-a"}, "", "mesh", 1, 3, log, "mesh-left-v1")).has_value());
    GRAPHICS_ENGINE_CHECK(
            graph.AddNode(MakeNode("right", {"source-a"}, "", "mesh", 1, 4, log, "mesh-right-v1")).has_value());
    GRAPHICS_ENGINE_CHECK(
            graph.AddNode(MakeNode("root", {"left", "right", "source-b"}, "", "package", 1, 5, log)).has_value());

    const auto first = graph.Build();
    GRAPHICS_ENGINE_CHECK(first.has_value());
    GRAPHICS_ENGINE_CHECK(first->BuildOrder ==
                          std::vector<std::string>({"source-a", "left", "right", "source-b", "root"}));
    GRAPHICS_ENGINE_CHECK(first->Rebuilt.size() == 5 && first->Reused.empty());
    GRAPHICS_ENGINE_CHECK(first->Artifacts.size() == 5);
    GRAPHICS_ENGINE_CHECK(first->Artifacts.at("left").Fingerprint != first->Artifacts.at("right").Fingerprint);
    GRAPHICS_ENGINE_CHECK(first->Artifacts.at("left").Bytes != first->Artifacts.at("right").Bytes);
    log.clear();

    const auto warm = graph.Build();
    GRAPHICS_ENGINE_CHECK(warm.has_value());
    GRAPHICS_ENGINE_CHECK(warm->Rebuilt.empty() && warm->Reused.size() == 5);
    GRAPHICS_ENGINE_CHECK(log.empty());

    GRAPHICS_ENGINE_CHECK(graph.AddNode(MakeNode("source-a", {}, "content-a2", "importer", 1, 6, log)).has_value());
    const auto changedLeaf = graph.Build();
    GRAPHICS_ENGINE_CHECK(changedLeaf.has_value());
    GRAPHICS_ENGINE_CHECK(changedLeaf->Rebuilt == std::vector<std::string>({"source-a", "left", "right", "root"}));
    GRAPHICS_ENGINE_CHECK(changedLeaf->Reused == std::vector<std::string>({"source-b"}));

    CookingGraph renamed;
    GRAPHICS_ENGINE_CHECK(renamed.AddNode(MakeNode("old-name", {}, "same-content", "importer", 1, 7, log)).has_value());
    GRAPHICS_ENGINE_CHECK(renamed.Build().has_value());
    GRAPHICS_ENGINE_CHECK(renamed.RemoveNode("old-name").has_value());
    GRAPHICS_ENGINE_CHECK(
            renamed.AddNode(MakeNode("new-name", {}, "same-content", "importer", 1, 7, log)).has_value());
    const auto renamedResult = renamed.Build();
    GRAPHICS_ENGINE_CHECK(renamedResult.has_value());
    GRAPHICS_ENGINE_CHECK(renamedResult->Reused == std::vector<std::string>({"new-name"}));
    GRAPHICS_ENGINE_CHECK(renamedResult->Artifacts.at("new-name").Bytes.back() == static_cast<std::byte>(7));

    CookingGraph shared;
    GRAPHICS_ENGINE_CHECK(shared.AddNode(MakeNode("shared-a", {}, "same-source", "mesh", 1, 42, log)).has_value());
    GRAPHICS_ENGINE_CHECK(shared.AddNode(MakeNode("shared-b", {}, "same-source", "mesh", 1, 42, log)).has_value());
    log.clear();
    const auto sharedResult = shared.Build();
    GRAPHICS_ENGINE_CHECK(sharedResult.has_value());
    GRAPHICS_ENGINE_CHECK(sharedResult->Rebuilt == std::vector<std::string>({"shared-a"}));
    GRAPHICS_ENGINE_CHECK(sharedResult->Reused == std::vector<std::string>({"shared-b"}));
    GRAPHICS_ENGINE_CHECK(sharedResult->Artifacts.at("shared-a").Fingerprint ==
                          sharedResult->Artifacts.at("shared-b").Fingerprint);
    GRAPHICS_ENGINE_CHECK(sharedResult->Artifacts.at("shared-a").Bytes ==
                          sharedResult->Artifacts.at("shared-b").Bytes);
    GRAPHICS_ENGINE_CHECK(log == std::vector<std::string>({"42"}));

    CookingGraph toolVersion;
    GRAPHICS_ENGINE_CHECK(toolVersion.AddNode(MakeNode("asset", {}, "same", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(toolVersion.Build().has_value());
    GRAPHICS_ENGINE_CHECK(toolVersion.AddNode(MakeNode("asset", {}, "same", "tool", 2, 2, log)).has_value());
    const auto toolChanged = toolVersion.Build();
    GRAPHICS_ENGINE_CHECK(toolChanged.has_value());
    GRAPHICS_ENGINE_CHECK(toolChanged->Rebuilt == std::vector<std::string>({"asset"}));

    CookingGraph missing;
    GRAPHICS_ENGINE_CHECK(missing.AddNode(MakeNode("dependent", {"absent"}, "", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(missing.Build().error().Code == ECookError::MISSING_INPUT);

    CookingGraph cycle;
    GRAPHICS_ENGINE_CHECK(cycle.AddNode(MakeNode("a", {"b"}, "", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(cycle.AddNode(MakeNode("b", {"a"}, "", "tool", 1, 2, log)).has_value());
    GRAPHICS_ENGINE_CHECK(cycle.Build().error().Code == ECookError::CYCLIC_GRAPH);

    CookingGraph atomic;
    GRAPHICS_ENGINE_CHECK(atomic.AddNode(MakeNode("stable", {}, "stable", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(atomic.AddNode(MakeNode("fails", {"stable"}, "", "tool", 1, 2, log)).has_value());
    GRAPHICS_ENGINE_CHECK(atomic.Build().has_value());
    GRAPHICS_ENGINE_CHECK(atomic.AddNode(MakeNode("stable", {}, "changed", "tool", 1, 3, log)).has_value());
    NAssetPipeline::CookNode failing = MakeNode("fails", {"stable"}, "", "tool", 1, 4, log);
    failing.Run = [](std::span<const NAssetPipeline::CookArtifact>) {
        return std::expected<std::vector<std::byte>, std::string>{std::unexpected("intentional failure")};
    };
    GRAPHICS_ENGINE_CHECK(atomic.AddNode(std::move(failing)).has_value());
    const auto failed = atomic.Build();
    GRAPHICS_ENGINE_CHECK(!failed && failed.error().Code == ECookError::BUILD_FAILED);
    GRAPHICS_ENGINE_CHECK(atomic.AddNode(MakeNode("stable", {}, "stable", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(atomic.AddNode(MakeNode("fails", {"stable"}, "", "tool", 1, 2, log)).has_value());
    const auto afterFailure = atomic.Build();
    GRAPHICS_ENGINE_CHECK(afterFailure.has_value());
    GRAPHICS_ENGINE_CHECK(afterFailure->Rebuilt.empty() && afterFailure->Reused.size() == 2);

    CookingGraph bounded;
    GRAPHICS_ENGINE_CHECK(bounded.AddNode(MakeNode("base", {}, "base-content", "tool", 1, 1, log)).has_value());
    const auto baseBuild = bounded.Build();
    GRAPHICS_ENGINE_CHECK(baseBuild.has_value());
    GRAPHICS_ENGINE_CHECK(baseBuild->Rebuilt == std::vector<std::string>({"base"}));

    std::vector<std::string> boundedNodeIds;
    std::string previousNode = "base";
    const std::string largeFingerprint(1024, 's');
    for (std::size_t index = 0; index < 70; ++index) {
        const std::string id = "bounded-" + std::to_string(index);
        GRAPHICS_ENGINE_CHECK(
                bounded.AddNode(MakeNode(id, {previousNode}, largeFingerprint, "tool", 1, 2, log)).has_value());
        boundedNodeIds.push_back(id);
        previousNode = id;
    }
    const auto keyLimit = bounded.Build();
    GRAPHICS_ENGINE_CHECK(!keyLimit && keyLimit.error().Code == ECookError::LIMIT_EXCEEDED);
    for (const std::string& id: boundedNodeIds) {
        GRAPHICS_ENGINE_CHECK(bounded.RemoveNode(id).has_value());
    }
    const auto afterLimit = bounded.Build();
    GRAPHICS_ENGINE_CHECK(afterLimit.has_value());
    GRAPHICS_ENGINE_CHECK(afterLimit->Rebuilt.empty());
    GRAPHICS_ENGINE_CHECK(afterLimit->Reused == std::vector<std::string>({"base"}));

    CookingGraph nodeLimit;
    for (std::size_t index = 0; index < NAssetPipeline::MAX_COOK_NODES; ++index) {
        const std::string id = "node-" + std::to_string(index);
        GRAPHICS_ENGINE_CHECK(nodeLimit.AddNode(MakeNode(id, {}, "source", "tool", 1, 1, log)).has_value());
    }
    GRAPHICS_ENGINE_CHECK(nodeLimit.GetNodeCount() == NAssetPipeline::MAX_COOK_NODES);
    const auto overLimit = nodeLimit.AddNode(MakeNode("node-over-limit", {}, "source", "tool", 1, 1, log));
    GRAPHICS_ENGINE_CHECK(!overLimit && overLimit.error().Code == ECookError::LIMIT_EXCEEDED);

    CookingGraph invalid;
    GRAPHICS_ENGINE_CHECK(!invalid.AddNode(MakeNode("self", {"self"}, "", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(invalid.AddNode(MakeNode("one", {}, "x", "tool", 1, 1, log)).has_value());
    GRAPHICS_ENGINE_CHECK(invalid.AddNode(MakeNode("one", {}, "y", "tool", 1, 2, log)).has_value());
    GRAPHICS_ENGINE_CHECK(invalid.GetNodeCount() == 1);

    return 0;
}

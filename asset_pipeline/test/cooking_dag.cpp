#include <cstddef>
#include <cstdlib>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <GraphicsEngine/asset_pipeline/cooking_dag.h>

namespace {

void Check(bool condition) {
    if (!condition) {
        std::abort();
    }
}

NAssetPipeline::CookNode MakeNode(std::string id,
                                  std::vector<std::string> inputs,
                                  std::string source,
                                  std::string tool,
                                  std::size_t version,
                                  int value,
                                  std::vector<std::string>& log) {
    NAssetPipeline::CookNode node;
    node.Id = std::move(id);
    node.Inputs = std::move(inputs);
    node.SourceFingerprint = std::move(source);
    node.SettingsFingerprint = "settings-v1";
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
    Check(graph.AddNode(MakeNode("source-a", {}, "content-a", "importer", 1, 1, log)).has_value());
    Check(graph.AddNode(MakeNode("source-b", {}, "content-b", "importer", 1, 2, log)).has_value());
    Check(graph.AddNode(MakeNode("left", {"source-a"}, "", "mesh", 1, 3, log)).has_value());
    Check(graph.AddNode(MakeNode("right", {"source-a"}, "", "mesh", 1, 4, log)).has_value());
    Check(graph.AddNode(MakeNode("root", {"left", "right", "source-b"}, "", "package", 1, 5, log)).has_value());

    const auto first = graph.Build();
    Check(first.has_value());
    Check(first->BuildOrder == std::vector<std::string>({"source-a", "source-b", "left", "right", "root"}));
    Check(first->Rebuilt.size() == 5 && first->Reused.empty());
    Check(first->Artifacts.size() == 5);
    log.clear();

    const auto warm = graph.Build();
    Check(warm.has_value());
    Check(warm->Rebuilt.empty() && warm->Reused.size() == 5);
    Check(log.empty());

    Check(graph.AddNode(MakeNode("source-a", {}, "content-a2", "importer", 1, 6, log)).has_value());
    const auto changedLeaf = graph.Build();
    Check(changedLeaf.has_value());
    Check(changedLeaf->Rebuilt == std::vector<std::string>({"source-a", "left", "right", "root"}));
    Check(changedLeaf->Reused == std::vector<std::string>({"source-b"}));

    CookingGraph renamed;
    Check(renamed.AddNode(MakeNode("old-name", {}, "same-content", "importer", 1, 7, log)).has_value());
    Check(renamed.Build().has_value());
    Check(renamed.RemoveNode("old-name").has_value());
    Check(renamed.AddNode(MakeNode("new-name", {}, "same-content", "importer", 1, 99, log)).has_value());
    const auto renamedResult = renamed.Build();
    Check(renamedResult.has_value());
    Check(renamedResult->Reused == std::vector<std::string>({"new-name"}));
    Check(renamedResult->Artifacts.at("new-name").Bytes.back() == static_cast<std::byte>(7));

    CookingGraph toolVersion;
    Check(toolVersion.AddNode(MakeNode("asset", {}, "same", "tool", 1, 1, log)).has_value());
    Check(toolVersion.Build().has_value());
    Check(toolVersion.AddNode(MakeNode("asset", {}, "same", "tool", 2, 2, log)).has_value());
    const auto toolChanged = toolVersion.Build();
    Check(toolChanged.has_value());
    Check(toolChanged->Rebuilt == std::vector<std::string>({"asset"}));

    CookingGraph missing;
    Check(missing.AddNode(MakeNode("dependent", {"absent"}, "", "tool", 1, 1, log)).has_value());
    Check(missing.Build().error().Code == ECookError::MISSING_INPUT);

    CookingGraph cycle;
    Check(cycle.AddNode(MakeNode("a", {"b"}, "", "tool", 1, 1, log)).has_value());
    Check(cycle.AddNode(MakeNode("b", {"a"}, "", "tool", 1, 2, log)).has_value());
    Check(cycle.Build().error().Code == ECookError::CYCLIC_GRAPH);

    CookingGraph atomic;
    Check(atomic.AddNode(MakeNode("stable", {}, "stable", "tool", 1, 1, log)).has_value());
    Check(atomic.AddNode(MakeNode("fails", {"stable"}, "", "tool", 1, 2, log)).has_value());
    Check(atomic.Build().has_value());
    Check(atomic.AddNode(MakeNode("stable", {}, "changed", "tool", 1, 3, log)).has_value());
    NAssetPipeline::CookNode failing = MakeNode("fails", {"stable"}, "", "tool", 1, 4, log);
    failing.Run = [](std::span<const NAssetPipeline::CookArtifact>) {
        return std::expected<std::vector<std::byte>, std::string>{std::unexpected("intentional failure")};
    };
    Check(atomic.AddNode(std::move(failing)).has_value());
    const auto failed = atomic.Build();
    Check(!failed && failed.error().Code == ECookError::BUILD_FAILED);
    Check(atomic.AddNode(MakeNode("stable", {}, "stable", "tool", 1, 1, log)).has_value());
    Check(atomic.AddNode(MakeNode("fails", {"stable"}, "", "tool", 1, 2, log)).has_value());
    const auto afterFailure = atomic.Build();
    Check(afterFailure.has_value());
    Check(afterFailure->Rebuilt.empty() && afterFailure->Reused.size() == 2);

    CookingGraph invalid;
    Check(!invalid.AddNode(MakeNode("self", {"self"}, "", "tool", 1, 1, log)).has_value());
    Check(invalid.AddNode(MakeNode("one", {}, "x", "tool", 1, 1, log)).has_value());
    Check(invalid.AddNode(MakeNode("one", {}, "y", "tool", 1, 2, log)).has_value());
    Check(invalid.GetNodeCount() == 1);

    return 0;
}

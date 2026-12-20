#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace NAssetPipeline {

inline constexpr std::size_t MAX_COOK_NODES = 4096;
inline constexpr std::size_t MAX_COOK_EDGES = 16384;
inline constexpr std::size_t MAX_COOK_ARTIFACT_BYTES = 256ULL * 1024 * 1024;
inline constexpr std::size_t MAX_COOK_CACHE_BYTES = 256ULL * 1024 * 1024;
inline constexpr std::size_t MAX_COOK_CACHE_ENTRIES = 4096;
inline constexpr std::size_t MAX_COOK_KEY_BYTES = 64ULL * 1024;

struct CookArtifact final {
    std::string Fingerprint;
    std::vector<std::byte> Bytes;
};

struct CookNode final {
    std::string Id;
    std::vector<std::string> Inputs;
    std::string SourceFingerprint;
    std::string SettingsFingerprint;
    std::string Tool;
    std::uint32_t ToolVersion = 0;
    std::function<std::expected<std::vector<std::byte>, std::string>(std::span<const CookArtifact>)> Run;
};

enum class ECookError {
    INVALID_NODE,
    MISSING_INPUT,
    CYCLIC_GRAPH,
    LIMIT_EXCEEDED,
    BUILD_FAILED,
    BUILD_THREW,
};

struct CookDiagnostic final {
    ECookError Code;
    std::string Node;
    std::string Detail;
};

struct CookBuildResult final {
    std::map<std::string, CookArtifact> Artifacts;
    std::vector<std::string> BuildOrder;
    std::vector<std::string> Rebuilt;
    std::vector<std::string> Reused;
};

class CookingGraph final {
public:
    [[nodiscard]] std::expected<void, CookDiagnostic> AddNode(CookNode node);
    [[nodiscard]] std::expected<void, CookDiagnostic> RemoveNode(const std::string& id);
    [[nodiscard]] std::expected<CookBuildResult, CookDiagnostic> Build();

    [[nodiscard]] std::size_t GetNodeCount() const noexcept;

private:
    std::map<std::string, CookNode> m_nodes;
    std::map<std::string, CookArtifact> m_cache;
};

} // namespace NAssetPipeline

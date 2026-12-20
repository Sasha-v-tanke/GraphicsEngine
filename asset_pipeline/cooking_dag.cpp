#include "cooking_dag.h"

#include <algorithm>
#include <set>
#include <utility>

namespace NAssetPipeline {
namespace {

bool IsValidName(const std::string& value) {
    return !value.empty() && value.size() <= 256;
}

bool AppendField(std::string& destination, const std::string& value) {
    const std::string prefix = std::to_string(value.size()) + ':';
    if (prefix.size() > MAX_COOK_KEY_BYTES - destination.size() ||
        value.size() > MAX_COOK_KEY_BYTES - destination.size() - prefix.size()) {
        return false;
    }
    destination += prefix;
    destination += value;
    return true;
}

std::expected<std::string, CookDiagnostic> MakeFingerprint(const CookNode& node,
                                                           const std::vector<CookArtifact>& inputs) {
    std::string fingerprint;
    if (!AppendField(fingerprint, node.SourceFingerprint) || !AppendField(fingerprint, node.Tool) ||
        !AppendField(fingerprint, std::to_string(node.ToolVersion)) ||
        !AppendField(fingerprint, node.SettingsFingerprint)) {
        return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, node.Id, "cook key exceeds limit"});
    }
    for (const CookArtifact& input: inputs) {
        if (!AppendField(fingerprint, input.Fingerprint)) {
            return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, node.Id, "cook key exceeds limit"});
        }
    }
    return fingerprint;
}

} // namespace

std::expected<void, CookDiagnostic> CookingGraph::AddNode(CookNode node) {
    if (!IsValidName(node.Id) || !IsValidName(node.Tool) || node.ToolVersion == 0 || !node.Run ||
        node.SourceFingerprint.size() > 1024 || node.SettingsFingerprint.size() > 1024 ||
        node.Inputs.size() > MAX_COOK_EDGES) {
        return std::unexpected(CookDiagnostic{ECookError::INVALID_NODE, node.Id, "invalid node description"});
    }
    std::set<std::string> uniqueInputs;
    for (const std::string& input: node.Inputs) {
        if (!IsValidName(input) || input == node.Id || !uniqueInputs.insert(input).second) {
            return std::unexpected(CookDiagnostic{ECookError::INVALID_NODE, node.Id, "invalid input edge"});
        }
    }
    if (!m_nodes.contains(node.Id) && m_nodes.size() >= MAX_COOK_NODES) {
        return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, node.Id, "node limit exceeded"});
    }
    std::size_t edgeCount = node.Inputs.size();
    for (const auto& [id, existing]: m_nodes) {
        if (id != node.Id) {
            edgeCount += existing.Inputs.size();
        }
    }
    if (edgeCount > MAX_COOK_EDGES) {
        return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, node.Id, "edge limit exceeded"});
    }
    const std::string id = node.Id;
    m_nodes.insert_or_assign(id, std::move(node));
    return {};
}

std::expected<void, CookDiagnostic> CookingGraph::RemoveNode(const std::string& id) {
    if (m_nodes.erase(id) == 0) {
        return std::unexpected(CookDiagnostic{ECookError::INVALID_NODE, id, "node does not exist"});
    }
    return {};
}

std::expected<CookBuildResult, CookDiagnostic> CookingGraph::Build() {
    std::map<std::string, std::size_t> remainingInputs;
    std::map<std::string, std::vector<std::string>> dependents;
    for (const auto& [id, node]: m_nodes) {
        remainingInputs.emplace(id, node.Inputs.size());
        for (const std::string& input: node.Inputs) {
            if (!m_nodes.contains(input)) {
                return std::unexpected(CookDiagnostic{ECookError::MISSING_INPUT, id, input});
            }
            dependents[input].push_back(id);
        }
    }

    std::set<std::string> ready;
    for (const auto& [id, count]: remainingInputs) {
        if (count == 0) {
            ready.insert(id);
        }
    }

    std::vector<std::string> order;
    order.reserve(m_nodes.size());
    while (!ready.empty()) {
        const std::string id = *ready.begin();
        ready.erase(ready.begin());
        order.push_back(id);
        const auto found = dependents.find(id);
        if (found == dependents.end()) {
            continue;
        }
        for (const std::string& dependent: found->second) {
            std::size_t& count = remainingInputs.at(dependent);
            --count;
            if (count == 0) {
                ready.insert(dependent);
            }
        }
    }
    if (order.size() != m_nodes.size()) {
        return std::unexpected(CookDiagnostic{ECookError::CYCLIC_GRAPH, {}, "cooking graph contains a cycle"});
    }

    CookBuildResult result;
    result.BuildOrder = order;
    std::map<std::string, CookArtifact> stagedCache = m_cache;
    std::size_t cacheBytes = 0;
    for (const auto& [key, artifact]: stagedCache) {
        if (artifact.Bytes.size() > MAX_COOK_CACHE_BYTES - cacheBytes) {
            return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, {}, "cook cache byte limit exceeded"});
        }
        cacheBytes += artifact.Bytes.size();
    }
    for (const std::string& id: order) {
        const CookNode& node = m_nodes.at(id);
        std::vector<CookArtifact> inputs;
        inputs.reserve(node.Inputs.size());
        for (const std::string& input: node.Inputs) {
            inputs.push_back(result.Artifacts.at(input));
        }
        std::sort(inputs.begin(), inputs.end(), [](const CookArtifact& left, const CookArtifact& right) {
            return left.Fingerprint < right.Fingerprint;
        });
        const std::expected<std::string, CookDiagnostic> fingerprint = MakeFingerprint(node, inputs);
        if (!fingerprint) {
            return std::unexpected(fingerprint.error());
        }
        const auto cached = stagedCache.find(*fingerprint);
        if (cached != stagedCache.end()) {
            result.Artifacts.emplace(id, cached->second);
            result.Reused.push_back(id);
            continue;
        }

        try {
            std::expected<std::vector<std::byte>, std::string> built = node.Run(inputs);
            if (!built) {
                return std::unexpected(CookDiagnostic{ECookError::BUILD_FAILED,
                                                      id,
                                                      built.error().substr(0, 256)});
            }
            if (built->empty() || built->size() > MAX_COOK_ARTIFACT_BYTES ||
                built->size() > MAX_COOK_CACHE_BYTES - cacheBytes) {
                return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, id, "invalid artifact size"});
            }
            CookArtifact artifact{*fingerprint, std::move(*built)};
            cacheBytes += artifact.Bytes.size();
            stagedCache.emplace(*fingerprint, artifact);
            result.Artifacts.emplace(id, std::move(artifact));
            result.Rebuilt.push_back(id);
        } catch (...) {
            return std::unexpected(CookDiagnostic{ECookError::BUILD_THREW, id, "cook callback threw"});
        }
        if (stagedCache.size() > MAX_COOK_CACHE_ENTRIES) {
            return std::unexpected(CookDiagnostic{ECookError::LIMIT_EXCEEDED, id, "cache entry limit exceeded"});
        }
    }

    m_cache = std::move(stagedCache);
    return result;
}

std::size_t CookingGraph::GetNodeCount() const noexcept {
    return m_nodes.size();
}

} // namespace NAssetPipeline

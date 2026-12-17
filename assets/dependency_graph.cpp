#include "dependency_graph.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace NAssets {
namespace {

[[nodiscard]] auto EdgeKey(const DependencyEdge& edge) {
    return std::tie(edge.Source,
                    edge.Target,
                    edge.SubassetKey,
                    edge.Type,
                    edge.SchemaVersion,
                    edge.Policy,
                    edge.Origin,
                    edge.Provenance);
}

[[nodiscard]] bool DiagnosticLess(const DependencyDiagnostic& first, const DependencyDiagnostic& second) {
    return std::tie(first.Source, first.Target, first.Provenance, first.Code) <
           std::tie(second.Source, second.Target, second.Provenance, second.Code);
}

void AddReverseEdges(const DependencySnapshot& snapshot, std::map<AssetId, std::set<AssetId>>& reverse) {
    for (const DependencyEdge& edge: snapshot.Edges()) {
        if (edge.Policy == EDependencyPolicy::HARD) {
            reverse[edge.Target].insert(edge.Source);
        }
    }
}

} // namespace

std::shared_ptr<const RegistrySnapshot> DependencySnapshot::Registry() const noexcept {
    return m_registry;
}

const std::vector<DependencyEdge>& DependencySnapshot::Edges() const noexcept {
    return m_edges;
}

const std::vector<DependencyDiagnostic>& DependencySnapshot::Unresolved() const noexcept {
    return m_unresolved;
}

const std::vector<AssetId>& DependencySnapshot::TopologicalOrder() const noexcept {
    return m_order;
}

std::shared_ptr<const DependencySnapshot> DependencyGraph::Snapshot() const {
    std::lock_guard lock(m_mutex);
    return m_snapshot;
}

std::expected<std::vector<AssetId>, std::vector<DependencyDiagnostic>>
DependencyGraph::Update(std::shared_ptr<const RegistrySnapshot> registry,
                        std::span<const DependencyEdge> edges,
                        std::span<const AssetId> changedSources) {
    std::lock_guard lock(m_mutex);
    std::vector<DependencyDiagnostic> errors;
    if (registry == nullptr || edges.size() > MAX_DEPENDENCY_EDGES || changedSources.size() > MAX_REGISTRY_SOURCES) {
        return std::unexpected(std::vector{DependencyDiagnostic{EDependencyError::LIMIT_EXCEEDED, {}, {}, {}}});
    }
    // Validate borrowed strings before copying them into staging storage or diagnostics.
    for (const DependencyEdge& edge: edges) {
        if (!IsValidAssetRefToken(edge.Type) || !IsValidAssetRefToken(edge.Provenance) ||
            (edge.SubassetKey && !IsValidAssetRefToken(*edge.SubassetKey)) || edge.SchemaVersion == 0 ||
            (edge.Policy != EDependencyPolicy::HARD && edge.Policy != EDependencyPolicy::SOFT &&
             edge.Policy != EDependencyPolicy::OPTIONAL) ||
            (edge.Origin != EDependencyOrigin::IMPORTER && edge.Origin != EDependencyOrigin::METADATA)) {
            errors.push_back({EDependencyError::INVALID_EDGE, edge.Source, edge.Target, {}});
        }
    }
    if (!errors.empty()) {
        std::sort(errors.begin(), errors.end(), DiagnosticLess);
        return std::unexpected(std::move(errors));
    }

    std::shared_ptr<DependencySnapshot> next = std::make_shared<DependencySnapshot>();
    next->m_registry = std::move(registry);
    next->m_edges.assign(edges.begin(), edges.end());
    std::sort(
            next->m_edges.begin(),
            next->m_edges.end(),
            [](const DependencyEdge& first, const DependencyEdge& second) { return EdgeKey(first) < EdgeKey(second); });
    next->m_edges.erase(std::unique(next->m_edges.begin(), next->m_edges.end()), next->m_edges.end());

    std::map<AssetId, std::size_t> indegree;
    std::map<AssetId, std::set<AssetId>> reverse;
    for (const auto& [id, record]: next->m_registry->Records()) {
        indegree.emplace(id, 0);
    }
    for (const DependencyEdge& edge: next->m_edges) {
        if (next->m_registry->Find(edge.Source) == nullptr) {
            errors.push_back({EDependencyError::MISSING_SOURCE, edge.Source, edge.Target, edge.Provenance});
            continue;
        }
        const RegistryRecord* target = next->m_registry->Find(edge.Target);
        const SubassetRecord* subasset = nullptr;
        if (target != nullptr && edge.SubassetKey) {
            subasset = next->m_registry->FindSubasset(edge.Target, *edge.SubassetKey);
        }
        if (target != nullptr && target->SchemaVersion != edge.SchemaVersion) {
            errors.push_back({EDependencyError::SCHEMA_MISMATCH, edge.Source, edge.Target, edge.Provenance});
            continue;
        }
        if (target == nullptr || (edge.SubassetKey && subasset == nullptr)) {
            EDependencyError code = EDependencyError::MISSING_HARD;
            if (edge.Policy == EDependencyPolicy::SOFT) {
                code = EDependencyError::MISSING_SOFT;
            } else if (edge.Policy == EDependencyPolicy::OPTIONAL) {
                code = EDependencyError::MISSING_OPTIONAL;
            }
            DependencyDiagnostic diagnostic{code, edge.Source, edge.Target, edge.Provenance};
            if (edge.Policy == EDependencyPolicy::HARD) {
                errors.push_back(std::move(diagnostic));
            } else {
                next->m_unresolved.push_back(std::move(diagnostic));
            }
            continue;
        }
        const std::string& actualType = subasset == nullptr ? target->Type : subasset->Type;
        if (actualType != edge.Type) {
            errors.push_back({EDependencyError::TYPE_MISMATCH, edge.Source, edge.Target, edge.Provenance});
            continue;
        }
        if (edge.Policy == EDependencyPolicy::HARD && reverse[edge.Target].insert(edge.Source).second) {
            ++indegree.at(edge.Source);
        }
    }
    std::sort(errors.begin(), errors.end(), DiagnosticLess);
    if (!errors.empty()) {
        return std::unexpected(std::move(errors));
    }
    std::sort(next->m_unresolved.begin(), next->m_unresolved.end(), DiagnosticLess);

    std::set<AssetId> ready;
    for (const auto& [id, count]: indegree) {
        if (count == 0) {
            ready.insert(id);
        }
    }
    while (!ready.empty()) {
        const AssetId id = *ready.begin();
        ready.erase(ready.begin());
        next->m_order.push_back(id);
        for (const AssetId dependent: reverse[id]) {
            std::size_t& count = indegree.at(dependent);
            --count;
            if (count == 0) {
                ready.insert(dependent);
            }
        }
    }
    if (next->m_order.size() != indegree.size()) {
        std::map<AssetId, std::set<AssetId>> forward;
        for (const DependencyEdge& edge: next->m_edges) {
            if (edge.Policy == EDependencyPolicy::HARD) {
                forward[edge.Source].insert(edge.Target);
            }
        }
        AssetId cursor{};
        for (const auto& [id, count]: indegree) {
            if (count != 0) {
                cursor = id;
                break;
            }
        }
        std::set<AssetId> visited;
        while (visited.insert(cursor).second) {
            for (const AssetId target: forward[cursor]) {
                if (indegree.at(target) != 0) {
                    cursor = target;
                    break;
                }
            }
        }
        errors.push_back({EDependencyError::HARD_CYCLE, cursor, cursor, {}});
        return std::unexpected(std::move(errors));
    }

    std::set<AssetId> seeds(changedSources.begin(), changedSources.end());
    if (m_snapshot != nullptr) {
        std::set<DependencyEdge, decltype([](const DependencyEdge& first, const DependencyEdge& second) {
                     return EdgeKey(first) < EdgeKey(second);
                 })>
                oldEdges(m_snapshot->Edges().begin(), m_snapshot->Edges().end());
        std::set<DependencyEdge, decltype(oldEdges)::key_compare> newEdges(next->m_edges.begin(), next->m_edges.end());
        for (const DependencyEdge& edge: oldEdges) {
            if (!newEdges.contains(edge)) {
                seeds.insert(edge.Source);
            }
        }
        for (const DependencyEdge& edge: newEdges) {
            if (!oldEdges.contains(edge)) {
                seeds.insert(edge.Source);
            }
        }
        AddReverseEdges(*m_snapshot, reverse);
    } else {
        for (const auto& [id, record]: next->m_registry->Records()) {
            seeds.insert(id);
        }
    }
    std::set<AssetId> affected;
    std::set<AssetId> queued(seeds);
    std::vector<AssetId> queue(seeds.begin(), seeds.end());
    for (std::size_t index = 0; index < queue.size(); ++index) {
        const AssetId id = queue[index];
        if (!affected.insert(id).second) {
            continue;
        }
        for (const AssetId dependent: reverse[id]) {
            if (queued.insert(dependent).second) {
                queue.push_back(dependent);
            }
        }
    }
    std::vector<AssetId> result(affected.begin(), affected.end());
    m_snapshot = std::move(next);
    return result;
}

} // namespace NAssets

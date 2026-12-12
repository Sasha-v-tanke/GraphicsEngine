#include "completion_set.h"

#include <algorithm>
#include <utility>

#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NGraphics {

CompletionSet::CompletionSet(CompletionPoint point) noexcept
    : m_single(point) {
}

CompletionSet::CompletionSet(std::span<const CompletionPoint> points) {
    std::vector<CompletionPoint> unique;
    unique.reserve(points.size());
    for (const CompletionPoint point: points) {
        if (!point.IsValid()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid point in GPU completion set");
        }
        if (std::ranges::find(unique, point) == unique.end()) {
            unique.push_back(point);
        }
    }
    if (unique.size() == 1) {
        m_single = unique.front();
    } else if (!unique.empty()) {
        m_points = std::make_shared<const std::vector<CompletionPoint>>(std::move(unique));
    }
}

std::span<const CompletionPoint> CompletionSet::GetPoints() const noexcept {
    if (m_points) {
        return *m_points;
    }
    if (m_single.IsValid()) {
        return {&m_single, 1};
    }
    return {};
}

} // namespace NGraphics

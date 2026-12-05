#pragma once

#include <memory>
#include <span>
#include <vector>

#include <GraphicsEngine/graphics/completion_point.h>

namespace NGraphics {

enum class ECompletionStatus {
    PENDING,
    SUCCEEDED,
    // All work is safe to retire, and at least one token failed.
    FAILED,
};

// Shutdown proof for all submissions of the queried owner.
enum class ESubmissionDrainStatus {
    UNCONFIRMED,
    DRAINED,
    DEVICE_LOST,
};

// An immutable conjunction of submission points. Empty means no accepted work.
// A singleton can be captured after submission without allocating.
class CompletionSet final {
public:
    CompletionSet() = default;
    explicit CompletionSet(CompletionPoint point) noexcept;
    explicit CompletionSet(std::span<const CompletionPoint> points);

    [[nodiscard]] std::span<const CompletionPoint> GetPoints() const noexcept;

private:
    CompletionPoint m_single;
    std::shared_ptr<const std::vector<CompletionPoint>> m_points;
};

} // namespace NGraphics

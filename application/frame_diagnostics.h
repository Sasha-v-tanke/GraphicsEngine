#pragma once
#include <cstdint>

#include <GraphicsEngine/application/view_registry.h>
namespace NApplication {
struct FrameDiagnostics {
    std::uint64_t Submitted = 0;
    std::uint64_t Completed = 0;
    std::uint64_t Recycled = 0;
    std::uint64_t Abandoned = 0;
    std::uint64_t ClearOnly = 0;
    EViewDiagnostic LastViewDiagnostic = EViewDiagnostic::NONE;
};
} // namespace NApplication

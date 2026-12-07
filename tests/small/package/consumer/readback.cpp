#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <span>

#include <GraphicsEngine/graphics/readback.h>

int main() {
    NGraphics::ReadbackOperation operation;
    static_assert(std::same_as<decltype(operation.GetBytes()), std::span<const std::byte>>);
    operation.Release();
    return operation.GetStatus() == NGraphics::EReadbackStatus::INVALID && !operation.Cancel() &&
                           operation.GetBytes().empty() && !operation.GetFailure()
                 ? EXIT_SUCCESS
                 : EXIT_FAILURE;
}

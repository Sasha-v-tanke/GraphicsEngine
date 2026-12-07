#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <span>

#include <GraphicsEngine/graphics/graphics.h>
#include <GraphicsEngine/graphics/readback.h>
#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>

namespace {

template<typename Call>
bool ReportsUnsupported(Call call) {
    try {
        call();
    } catch (const NCommon::Exception& error) {
        return error.code() == NCommon::EError::UNSUPPORTED;
    }
    return false;
}

} // namespace

int main() {
    NGraphics::Graphics graphics{NGraphics::GraphicsConfig{.RequiredCapabilities = {.Presentation = false}}};
    NGraphics::ReadbackOperation operation;
    static_assert(std::same_as<decltype(operation.GetBytes()), std::span<const std::byte>>);
    const bool buffer = ReportsUnsupported([&] { (void)graphics.ReadBuffer({}, {.SizeBytes = 1}); });
    const bool image = ReportsUnsupported([&] { (void)graphics.ReadImage({}, {}); });
    const bool progress = ReportsUnsupported([&] { graphics.PollReadbacks(); });
    return buffer && image && progress ? EXIT_SUCCESS : EXIT_FAILURE;
}

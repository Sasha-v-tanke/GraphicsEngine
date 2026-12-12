#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <span>

#include <GraphicsEngine/graphics/graphics.h>
#include <GraphicsEngine/graphics/memory_budget.h>
#include <GraphicsEngine/graphics/readback.h>
#include <GraphicsEngine/graphics/upload.h>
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
    const NGraphics::ImageUpload upload{.Region = {.Width = 1, .Height = 1}};
    static_assert(std::same_as<decltype(graphics.UploadImages({&upload, 1})), NGraphics::CompletionPoint>);
    bool rejectsEmptyUpload = false;
    try {
        (void)graphics.UploadImages({});
    } catch (const NCommon::Exception& error) {
        rejectsEmptyUpload = error.code() == NCommon::EError::INVALID_ARGUMENT;
    }
    const bool uploadProgress = ReportsUnsupported([&] { graphics.PollUploads(); });
    static_assert(std::same_as<decltype(graphics.GetMemoryBudgetSnapshot()),
                               std::shared_ptr<const NGraphics::MemoryBudgetSnapshot>>);
    graphics.RefreshMemoryBudget();
    const std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> memory = graphics.GetMemoryBudgetSnapshot();
    const bool unavailable = memory && memory->Heaps.empty() && !memory->StagingPending.CurrentBytes;
    return buffer && image && progress && rejectsEmptyUpload && uploadProgress && unavailable ? EXIT_SUCCESS
                                                                                              : EXIT_FAILURE;
}

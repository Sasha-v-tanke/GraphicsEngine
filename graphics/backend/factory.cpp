#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include <graphics/backend/backend.h>
#include <graphics/backend/factory.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NGraphics::NBackend {

namespace {

class UnavailableBackend final: public IGraphicsBackend {
public:
    [[nodiscard]] const GraphicsCapabilities& GetCapabilities() const noexcept override {
        return m_capabilities;
    }

    std::uint64_t SubmitFrame(FrameSubmission) override {
        Unsupported();
    }

    [[nodiscard]] bool IsCompleted(std::uint64_t) const override {
        Unsupported();
    }

    std::uint64_t CreateBuffer(const BufferDescriptor&) override {
        Unsupported();
    }
    void DestroyBuffer(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

    std::uint64_t CreateImage(const ImageDescriptor&) override {
        Unsupported();
    }
    void DestroyImage(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

    std::uint64_t CreateImageView(const ImageViewDescriptor&) override {
        Unsupported();
    }
    void DestroyImageView(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

    std::uint64_t CreateSampler(const SamplerDescriptor&) override {
        Unsupported();
    }
    void DestroySampler(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

    std::uint64_t CreateGraphicsPipeline(const GraphicsPipelineDescriptor&) override {
        Unsupported();
    }
    void DestroyGraphicsPipeline(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

private:
    [[noreturn]] static void Unsupported() {
        GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "No GPU is attached to this Graphics instance");
    }

private:
    GraphicsCapabilities m_capabilities;
};

} // namespace

std::unique_ptr<IGraphicsBackend> CreateGraphicsBackend(const GraphicsConfig& config) {
    if (!config.RequiredCapabilities.Presentation) {
        return std::make_unique<UnavailableBackend>();
    }
    GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_IMPLEMENTED, "Default graphics backend is not registered");
}

Graphics CreateGraphicsForBackend(std::unique_ptr<IGraphicsBackend> backend,
                                  const RequiredGraphicsCapabilities& requiredCapabilities) {
    return Graphics{std::move(backend), requiredCapabilities};
}

} // namespace NGraphics::NBackend

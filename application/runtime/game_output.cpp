#include "game_output.h"

#include <lib/common/error/exception.h>

#if defined(GRAPHICS_ENGINE_HAS_PRESENTATION)
    #include <renderer/presentation/completion_access.h>
    #include <renderer/presentation/presentation.h>
    #include <renderer/standard_graph.h>
#endif

namespace NApplication::NRuntime {
namespace {
thread_local GameOutputFactory g_factory = nullptr;

#if defined(GRAPHICS_ENGINE_HAS_PRESENTATION)
class GraphOutput final: public IGameOutput {
public:
    GraphOutput(NWindow::Window& window, const NGraphics::PresentationConfig& config)
        : m_window(window)
        , m_config(config) {
        Start();
    }
    void Start() override {
        if (!m_graphics) {
            m_graphics = std::make_unique<NRenderer::GraphPresentation>(m_window, m_config);
        }
    }
    void SetPresentationSize(int width, int height) override {
        m_graphics->SetPresentationSize(width, height);
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld&,
                                                  const NRenderer::RenderPlan& plan) override {
        // F-0095 publishes the selected view; F-0096 adds prepared opaque/depth submission.
        // Until then this composition deliberately uses the builder's explicit no-camera clear path.
        return NRenderer::NInternal::GraphCompletionAccess::Render(
                *m_graphics,
                plan.GetFrame(),
                [&](const auto& target) {
                    return NRenderer::BuildStandardGraph(plan.GetFrame(), plan, std::nullopt, target);
                });
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan,
                                                  const NRenderer::ViewSelection& view) override {
        if (world.GetFrame() != plan.GetFrame() || world.GetFrame() != view.GetFrame()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Game view frame mismatch");
        }
        return NRenderer::NInternal::GraphCompletionAccess::Render(
                *m_graphics,
                plan.GetFrame(),
                [&](const auto& target) { return NRenderer::BuildStandardViewGraph(plan, view, target).Graph; });
    }
    [[nodiscard]] NGraphics::ECompletionStatus
    GetCompletionStatus(const NGraphics::CompletionSet& completion) const override {
        return NRenderer::NInternal::GraphCompletionAccess::GetStatus(*m_graphics, completion);
    }

    [[nodiscard]] NGraphics::ESubmissionDrainStatus
    DrainSubmissions(const NGraphics::CompletionSet& completion) override {
        return NRenderer::NInternal::GraphCompletionAccess::Drain(*m_graphics, completion);
    }
    void Stop() noexcept override {
        m_graphics.reset();
    }

private:
    NWindow::Window& m_window;
    NGraphics::PresentationConfig m_config;
    std::unique_ptr<NRenderer::GraphPresentation> m_graphics;
};
#endif
} // namespace

void SetGameOutputFactoryForTests(GameOutputFactory factory) noexcept {
    g_factory = factory;
}

std::unique_ptr<IGameOutput> CreateGameOutput(NWindow::Window& window, const NGraphics::PresentationConfig& config) {
    if (g_factory) {
        auto output = g_factory(window, config);
        if (!output) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Game output factory returned null");
        }
        return output;
    }
#if defined(GRAPHICS_ENGINE_HAS_PRESENTATION)
    return std::make_unique<GraphOutput>(window, config);
#else
    (void)window;
    (void)config;
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Standard 3D Game requires Vulkan and GLFW");
#endif
}

} // namespace NApplication::NRuntime

#include "game_output.h"

#include <utility>

#include <lib/common/error/exception.h>

#if defined(GRAPHICS_ENGINE_HAS_PRESENTATION)
    #include <renderer/presentation/completion_access.h>
    #include <renderer/presentation/presentation.h>
#endif

namespace NApplication::NRuntime {
namespace {
thread_local GameOutputFactory g_factory = nullptr;

#if defined(GRAPHICS_ENGINE_HAS_PRESENTATION)
class GraphOutput final: public IGameOutput {
public:
    GraphOutput(NWindow::Window& window,
                const NGraphics::PresentationConfig& config,
                NResources::ResourceManager& resources)
        : m_window(window)
        , m_config(config)
        , m_resources(resources) {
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
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan) override {
        return TrySubmit(world, plan, NRenderer::ViewSelection{world.GetFrame(), 0, 0, {}});
    }
    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan,
                                                  const NRenderer::ViewSelection& view) override {
        if (world.GetFrame() != plan.GetFrame() || world.GetFrame() != view.GetFrame()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Game view frame mismatch");
        }
        NRenderer::GraphRenderResult result = m_graphics->Render(world, plan, view, m_resources);
        return {.Status = result.Submission.Status,
                .Completion = NGraphics::CompletionSet{result.Submission.Completion},
                .Failure = std::move(result.Submission.Failure)};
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
    NResources::ResourceManager& m_resources;
    std::unique_ptr<NRenderer::GraphPresentation> m_graphics;
};
#endif
} // namespace

void SetGameOutputFactoryForTests(GameOutputFactory factory) noexcept {
    g_factory = factory;
}

std::unique_ptr<IGameOutput> CreateGameOutput(NWindow::Window& window,
                                              const NGraphics::PresentationConfig& config,
                                              NResources::ResourceManager& resources) {
    if (g_factory) {
        auto output = g_factory(window, config);
        if (!output) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Game output factory returned null");
        }
        return output;
    }
#if defined(GRAPHICS_ENGINE_HAS_PRESENTATION)
    return std::make_unique<GraphOutput>(window, config, resources);
#else
    (void)window;
    (void)config;
    (void)resources;
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Standard 3D Game requires Vulkan and GLFW");
#endif
}

} // namespace NApplication::NRuntime

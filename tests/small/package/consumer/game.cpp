#include <memory>

#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/renderer/render_components.h>
#include <GraphicsEngine/scene/scene.h>
#include <GraphicsEngine/scene/scene_manager.h>

namespace NPackageTest {
struct GameSettings {};

class InstalledGame final: public NApplication::Application {
public:
    InstalledGame()
        : Application(
                  {.Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW}, .Game = NApplication::GameConfig{}}) {
        GetServices().Register<GameSettings, NScene::SceneManager>();
        const auto scene = GetScenes().CreateScene("installed-game");
        auto source = GetScenes().Acquire(scene);
        const auto camera = source->CreateEntity()
                                    .AddComponent<NRenderer::TransformComponent>()
                                    .AddComponent<NRenderer::CameraComponent>();
        source->CommitPending();
        GetScenes().Activate(scene);
        BindCamera(GetMainWindowView(), scene, camera.GetReference());
        (void)GetResources();
    }
};

// Compile/link the entire public Game setup without creating a window in the package test process.
std::unique_ptr<NApplication::Application> CreateInstalledGame() {
    return std::make_unique<InstalledGame>();
}
} // namespace NPackageTest

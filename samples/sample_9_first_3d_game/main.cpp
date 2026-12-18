#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/application/view_registry.h>
#include <GraphicsEngine/graphics/image.h>
#include <GraphicsEngine/graphics/material.h>
#include <GraphicsEngine/math/vector.h>
#include <GraphicsEngine/renderer/presentation/presentation.h>
#include <GraphicsEngine/renderer/render_components.h>
#include <GraphicsEngine/resources/image_loader.h>
#include <GraphicsEngine/resources/mesh_loader.h>
#include <GraphicsEngine/scene/scene.h>
#include <GraphicsEngine/scene/scene_handle.h>

namespace {

struct GameSession {
    std::uint32_t Starts = 0;
    std::uint32_t Stops = 0;
    std::atomic<std::uint32_t> Frames = 0;

    void Start(const NApplication::ServiceContext&) {
        ++Starts;
    }

    void Stop() {
        ++Stops;
    }
};

struct GameScene {
    NScene::SceneHandle Handle;
    std::shared_ptr<NScene::Scene> Scene;
    NEcs::EntityReference Model;
    NEcs::EntityReference Camera;
};

class First3DGame final: public NApplication::Application {
public:
    explicit First3DGame(const std::filesystem::path& assets)
        : Application({.Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
                       .MaxActiveFrames = 1,
                       .WorkerCount = 2,
                       .Game = NApplication::GameConfig{}})
        , m_session(GetServices().Register<GameSession>())
        , m_view(GetMainWindowView()) {
        NResources::ResourceManager& resources = GetResources();
        NRenderer::LoadStandardGraphShaders(resources);
        m_mesh = NResources::LoadMesh(resources, {"mesh", "first_3d_game/cube"}, assets / "cube.obj");
        m_image = NResources::LoadImage(resources, {"image", "first_3d_game/checker"}, assets / "checker.png");
        if (!resources.TryAcquire(m_mesh) || !resources.TryAcquire(m_image)) {
            throw std::runtime_error{"Mesh or image failed to load; check the assets directory"};
        }

        m_sampler = resources.Request<NGraphics::SamplerDescriptor>({"sampler", "first_3d_game/nearest"});
        resources.PublishReady(resources.BeginLoading(m_sampler),
                               std::make_shared<NGraphics::SamplerDescriptor>(
                                       NGraphics::SamplerDescriptor{.MinFilter = NGraphics::ESamplerFilter::Nearest,
                                                                    .MagFilter = NGraphics::ESamplerFilter::Nearest}));
        m_material = resources.Request<NGraphics::Material>({"material", "first_3d_game/checker"});
        m_pendingMaterial = std::make_shared<NGraphics::Material>(
                NResources::ResourceIdentity{"pipeline", "standard/opaque_textured"},
                std::vector<NGraphics::MaterialBindingLayoutEntry>{{
                        0,
                        NGraphics::EMaterialBindingType::CombinedImageSampler,
                        NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Fragment),
                }},
                std::vector<NGraphics::MaterialBinding>{{
                        .Binding = 0,
                        .Type = NGraphics::EMaterialBindingType::CombinedImageSampler,
                        .CombinedImageSampler = {resources.GetIdentity(m_image), resources.GetIdentity(m_sampler)},
                }});

        m_first = CreateScene("first", {-1.5F, 0.0F, 0.0F});
        m_second = CreateScene("second", {1.5F, 0.0F, 0.0F});
        GetScenes().Activate(m_first.Handle);
        BindCamera(m_view, m_first.Handle, m_first.Camera);
    }

    [[nodiscard]] const GameSession& GetSession() const noexcept {
        return m_session;
    }

    [[nodiscard]] bool HasSwitchedSceneAndCamera() const {
        const NApplication::ViewRegistry::CapturedView captured =
                GetServices().Get<NApplication::ViewRegistry>().Capture(m_view, GetScenes());
        return GetScenes().GetActiveHandle() == m_second.Handle && captured.Scene == m_second.Handle &&
               captured.Camera == m_second.Camera;
    }

private:
    GameScene CreateScene(const char* name, NMath::Vec3 position) {
        GameScene result;
        result.Handle = GetScenes().CreateScene(name);
        result.Scene = GetScenes().Acquire(result.Handle);
        result.Camera = result.Scene->CreateEntity("camera")
                                .AddComponent<NRenderer::TransformComponent>(
                                        NRenderer::TransformComponent{.Value = {.Translation = {0.0F, 0.0F, 5.0F}}})
                                .AddComponent<NRenderer::CameraComponent>(NRenderer::CameraComponent{
                                        .Projection = {1.04719755F, 4.0F / 3.0F, 0.1F, 100.0F}})
                                .GetReference();
        result.Model = result.Scene->CreateEntity("cube")
                               .AddComponent<NRenderer::TransformComponent>(
                                       NRenderer::TransformComponent{.Value = {.Translation = position}})
                               .AddComponent<NRenderer::RenderableComponent>(NRenderer::RenderableComponent{
                                       .Mesh = m_mesh,
                                       .Material = m_material,
                                       .ReadinessPolicy = NRenderer::EResourceReadinessPolicy::SKIP_OBJECT,
                               })
                               .GetReference();
        return result;
    }

    void OnUpdate() override {
        const std::uint32_t frame = ++m_session.Frames;
        if (frame == 1 && !GetResources().TryAcquire(m_material)) {
            std::cout << "Material is not READY; renderable is skipped until publication\n";
        }
        if (frame >= 240) {
            RequestShutdown();
        }
    }

    void OnPostUpdate() override {
        const std::uint32_t frame = m_session.Frames.load();
        GameScene& active = frame <= 120 ? m_first : m_second;
        NRenderer::TransformComponent& transform =
                active.Scene->GetWorld().GetComponent<NRenderer::TransformComponent>(active.Model.Identity);
        transform.Value.Translation.Y = static_cast<float>(frame % 120) * 0.005F;

        if (frame == 8) {
            NResources::ResourceManager& resources = GetResources();
            resources.PublishReady(resources.BeginLoading(m_material), std::move(m_pendingMaterial));
            std::cout << "Material READY; engine will prepare GPU resources on demand\n";
        }
        if (frame == 120) {
            // Requests commit at the next reserved frame. Both scenes keep the same resource handles and service.
            RequestSceneActivation(m_second.Handle);
            RequestCameraBinding(m_view, m_second.Handle, m_second.Camera);
        }
    }

private:
    GameSession& m_session;
    NApplication::ViewHandle m_view;
    NResources::ResourceHandle<NResources::MeshData> m_mesh;
    NResources::ResourceHandle<NResources::ImageData> m_image;
    NResources::ResourceHandle<NGraphics::SamplerDescriptor> m_sampler;
    NResources::ResourceHandle<NGraphics::Material> m_material;
    std::shared_ptr<NGraphics::Material> m_pendingMaterial;
    GameScene m_first;
    GameScene m_second;
};

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view{argv[1]} == "--check-assets") {
        try {
            NResources::ResourceManager resources;
            const std::filesystem::path assets{argv[2]};
            const auto mesh = NResources::LoadMesh(resources, {"mesh", "first_3d_game/cube"}, assets / "cube.obj");
            const auto image =
                    NResources::LoadImage(resources, {"image", "first_3d_game/checker"}, assets / "checker.png");
            return resources.TryAcquire(mesh) && resources.TryAcquire(image) ? 0 : 1;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    if (argc != 2) {
        std::cerr << "Usage: First3DGame <assets-directory>\n";
        return 2;
    }
    try {
        First3DGame application{argv[1]};
        application.Run();
        const NApplication::FrameDiagnostics diagnostics = application.GetFrameDiagnostics();
        const GameSession& session = application.GetSession();
        const bool switched = application.HasSwitchedSceneAndCamera();
        std::cout << "frames=" << session.Frames << " service starts=" << session.Starts << " stops=" << session.Stops
                  << " submitted=" << diagnostics.Submitted << " completed=" << diagnostics.Completed
                  << " recycled=" << diagnostics.Recycled << " scene_and_camera_switched=" << switched << '\n';
        return switched && session.Starts == 1 && session.Stops == 1 && diagnostics.Submitted != 0 &&
                               diagnostics.Submitted == diagnostics.Completed &&
                               diagnostics.Completed == diagnostics.Recycled
                     ? 0
                     : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#pragma once

#include <filesystem>
#include <stdexcept>

#include <GraphicsEngine/resources/image_loader.h>
#include <GraphicsEngine/resources/mesh_loader.h>

namespace NFirst3DGame {

struct StartupAssets {
    NResources::ResourceHandle<NResources::MeshData> Mesh;
    NResources::ResourceHandle<NResources::ImageData> Image;
};

[[nodiscard]] inline StartupAssets LoadRequiredAssets(NResources::ResourceManager& resources,
                                                      const std::filesystem::path& assets) {
    const auto mesh = NResources::LoadMesh(resources, {"mesh", "first_3d_game/cube"}, assets / "cube.obj");
    const auto image = NResources::LoadImage(resources, {"image", "first_3d_game/checker"}, assets / "checker.png");
    if (!resources.TryAcquire(mesh) || !resources.TryAcquire(image)) {
        throw std::runtime_error{"Mesh or image failed to load; check the assets directory"};
    }
    return {mesh, image};
}

} // namespace NFirst3DGame

#include <exception>
#include <filesystem>
#include <iostream>

#include <GraphicsEngine/resources/image_loader.h>
#include <GraphicsEngine/resources/mesh_loader.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: First3DGameAssets <assets-directory>\n";
        return 2;
    }
    try {
        NResources::ResourceManager resources;
        const std::filesystem::path assets{argv[1]};
        const auto mesh = NResources::LoadMesh(resources, {"mesh", "first_3d_game/cube"}, assets / "cube.obj");
        const auto image =
                NResources::LoadImage(resources, {"image", "first_3d_game/checker"}, assets / "checker.png");
        if (!resources.TryAcquire(mesh) || !resources.TryAcquire(image)) {
            std::cerr << "Mesh or image failed to load; check the assets directory\n";
            return 1;
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#include "../startup_assets.h"
#include "temporary_assets.h"

#include <exception>
#include <filesystem>
#include <iostream>
#include <string_view>

namespace {

template<typename T>
bool IsMissing(NResources::ResourceManager& resources, NResources::ResourceHandle<T> handle) {
    const auto failure = resources.GetFailure(handle);
    return resources.GetState(handle) == NResources::EResourceState::FAILED && failure &&
           failure->Code == NCommon::make_error_code(NCommon::EError::IO_ERROR) && !resources.GetCpuResource(handle) &&
           !resources.TryAcquire(handle);
}

template<typename T>
bool IsReady(NResources::ResourceManager& resources, NResources::ResourceHandle<T> handle) {
    return resources.GetState(handle) == NResources::EResourceState::READY && !resources.GetFailure(handle) &&
           resources.TryAcquire(handle).has_value();
}

bool CheckMissing(const std::filesystem::path& source, bool missingObj) {
    NFirst3DGame::TemporaryAssets assets;
    const char* validFile = missingObj ? "checker.png" : "cube.obj";
    std::filesystem::copy_file(source / validFile, assets.GetPath() / validFile);
    NResources::ResourceManager resources;
    try {
        (void)NFirst3DGame::LoadRequiredAssets(resources, assets.GetPath());
        return false;
    } catch (const std::runtime_error& error) {
        if (std::string_view{error.what()} != "Mesh or image failed to load; check the assets directory") {
            return false;
        }
    }
    const auto mesh = resources.Request<NResources::MeshData>({"mesh", "first_3d_game/cube"});
    const auto image = resources.Request<NResources::ImageData>({"image", "first_3d_game/checker"});
    return missingObj ? IsMissing(resources, mesh) && IsReady(resources, image)
                      : IsReady(resources, mesh) && IsMissing(resources, image);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: First3DGameAssets <assets-directory> [missing-obj|missing-png]\n";
        return 2;
    }
    try {
        const std::filesystem::path assets{argv[1]};
        if (argc == 3) {
            const std::string_view mode{argv[2]};
            if (mode != "missing-obj" && mode != "missing-png") {
                return 2;
            }
            if (!CheckMissing(assets, mode == "missing-obj")) {
                std::cerr << "Missing asset contract failed\n";
                return 1;
            }
            std::cout << mode << ": expected startup rejection, FAILED IO_ERROR without lease, other asset READY\n";
            return 0;
        }
        NResources::ResourceManager resources;
        const auto required = NFirst3DGame::LoadRequiredAssets(resources, assets);
        return IsReady(resources, required.Mesh) && IsReady(resources, required.Image) ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

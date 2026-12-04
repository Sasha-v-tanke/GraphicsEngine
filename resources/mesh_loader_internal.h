#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

#include <GraphicsEngine/resources/mesh_loader.h>
#include <GraphicsEngine/resources/sync_load_fault_hook.h>

namespace NResources::NMeshLoaderInternal {

[[nodiscard]] constexpr bool CanAppendMeshElements(std::size_t count, std::size_t additional) noexcept {
    constexpr std::size_t MAX_COUNT = std::numeric_limits<std::uint32_t>::max();
    return count <= MAX_COUNT && additional <= MAX_COUNT - count;
}

[[nodiscard]] ResourceHandle<MeshData> LoadMeshWithFaultHook(ResourceManager& resources,
                                                             ResourceIdentity identity,
                                                             const std::filesystem::path& path,
                                                             SyncLoadFaultHook hook);

} // namespace NResources::NMeshLoaderInternal

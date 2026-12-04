#pragma once

#include "sync_load_fault_hook.h"

#include <cstddef>
#include <limits>

#include <GraphicsEngine/resources/image_loader.h>

namespace NResources::NImageLoaderInternal {

[[nodiscard]] constexpr bool CanPassImageByteSizeToStb(std::size_t byteSize) noexcept {
    return byteSize <= static_cast<std::size_t>(std::numeric_limits<int>::max());
}

[[nodiscard]] ResourceHandle<ImageData> LoadImageWithFaultHook(ResourceManager& resources,
                                                               ResourceIdentity identity,
                                                               const std::filesystem::path& path,
                                                               SyncLoadFaultHook hook);

} // namespace NResources::NImageLoaderInternal

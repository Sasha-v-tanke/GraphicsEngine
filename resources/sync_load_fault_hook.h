#pragma once

namespace NResources {

enum class ESyncLoadStep {
    IMAGE_READ,
    IMAGE_PIXELS,
    IMAGE_PAYLOAD,
    IMAGE_FAILURE,
    SHADER_READ,
    SHADER_PAYLOAD,
    SHADER_FAILURE,
    MESH_FAILURE,
};

using SyncLoadFaultHook = void (*)(ESyncLoadStep);

inline void InjectSyncLoadFault(SyncLoadFaultHook hook, ESyncLoadStep step) {
    if (hook) {
        hook(step);
    }
}

} // namespace NResources

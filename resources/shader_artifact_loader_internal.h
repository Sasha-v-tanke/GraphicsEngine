#pragma once

#include <GraphicsEngine/resources/shader_artifact_loader.h>
#include <GraphicsEngine/resources/sync_load_fault_hook.h>

namespace NResources::NShaderArtifactLoaderInternal {

[[nodiscard]] ResourceHandle<ShaderArtifact> LoadShaderWithFaultHook(ResourceManager& resources,
                                                                     ResourceIdentity identity,
                                                                     const std::filesystem::path& path,
                                                                     EShaderStage stage,
                                                                     SyncLoadFaultHook hook);

} // namespace NResources::NShaderArtifactLoaderInternal

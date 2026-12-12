#pragma once

#include <renderer/presentation/presentation.h>

namespace NRenderer::NInternal {

[[nodiscard]] GraphPipelineProvider MakeStandardPipelineProvider(NResources::ResourceManager& resources);

} // namespace NRenderer::NInternal

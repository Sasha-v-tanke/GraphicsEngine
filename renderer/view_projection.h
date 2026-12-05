#pragma once

#include <GraphicsEngine/renderer/render_world.h>

namespace NRenderer::NInternal {

[[nodiscard]] NMath::Mat4 ViewProjection(const RenderView& view);

} // namespace NRenderer::NInternal

#pragma once

#include <GraphicsEngine/graphics/graphics_capabilities.h>

namespace NGraphics {

enum class EGraphicsBackend {
    DEFAULT,
};

struct GraphicsConfig {
    EGraphicsBackend Backend = EGraphicsBackend::DEFAULT;
    // Without a presentation requirement, standalone Graphics can represent an
    // unavailable GPU. GPU operations then report NCommon::EError::UNSUPPORTED.
    RequiredGraphicsCapabilities RequiredCapabilities;
};

} // namespace NGraphics

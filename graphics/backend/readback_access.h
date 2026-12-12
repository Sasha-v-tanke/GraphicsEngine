#pragma once

#include <cstdint>

#include <graphics/buffer.h>
#include <graphics/image.h>

namespace NGraphics {

class Graphics;

namespace NBackend {

class IGraphicsBackend;

// Only the Graphics that issued a live handle can resolve its backend resource ID.
class ReadbackAccess final {
public:
    [[nodiscard]] static IGraphicsBackend& GetBackend(Graphics& graphics) noexcept;
    [[nodiscard]] static std::uint64_t
    ResolveBuffer(const Graphics& graphics, const IGraphicsBackend& backend, BufferHandle handle);
    [[nodiscard]] static std::uint64_t
    ResolveImage(const Graphics& graphics, const IGraphicsBackend& backend, ImageHandle handle);
};

} // namespace NBackend
} // namespace NGraphics

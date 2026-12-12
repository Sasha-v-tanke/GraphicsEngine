#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include <GraphicsEngine/graphics/image.h>

namespace NGraphics {

enum class EImageUploadUsage {
    UNDEFINED,
    TRANSFER_SOURCE,
    TRANSFER_DESTINATION,
    SAMPLED, // Graphics shader stages.
    COLOR_ATTACHMENT,
    DEPTH_ATTACHMENT,
    COMPUTE_STORAGE_READ,
    COMPUTE_STORAGE_WRITE,
    COMPUTE_STORAGE_READ_WRITE,
};

struct ImageUploadRegion {
    std::uint32_t MipLevel = 0;
    std::uint32_t ArrayLayer = 0;
    EImageAspect Aspect = EImageAspect::Color;
    std::uint32_t OffsetX = 0;
    std::uint32_t OffsetY = 0;
    std::uint32_t Width = 0;
    std::uint32_t Height = 0;
    std::size_t SourceOffsetBytes = 0;
    // Zero means tight packing. Pitches and source offsets are in bytes of whole format blocks.
    std::size_t RowPitchBytes = 0;
};

struct ImageUpload {
    ImageHandle Destination;
    std::span<const std::byte> Bytes;
    ImageUploadRegion Region;
    EImageUploadUsage InitialUsage = EImageUploadUsage::UNDEFINED;
    EImageUploadUsage FinalUsage = EImageUploadUsage::SAMPLED;
};

} // namespace NGraphics

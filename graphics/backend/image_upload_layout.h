#pragma once

#include <cstddef>

#include <graphics/upload.h>

namespace NGraphics::NBackend {

inline constexpr std::size_t MAX_IMAGE_UPLOADS_PER_BATCH = 256;

struct ImageUploadLayout {
    std::size_t RowBytes = 0;
    std::size_t RowPitchBytes = 0;
    std::size_t RowCount = 0;
    std::size_t BlockBytes = 0;
};

[[nodiscard]] ImageUploadLayout
ValidateImageUploadLayout(const ImageDescriptor& descriptor, const ImageUploadRegion& region, std::size_t sourceSize);
void ValidateImageUploadUsage(const ImageDescriptor& descriptor, EImageUploadUsage usage, bool isInitial);

[[nodiscard]] bool IsSameImageSubresource(const ImageUploadRegion& left, const ImageUploadRegion& right) noexcept;
// Regions must already have passed layout validation.
void ValidateImageUploadPair(const ImageUpload& left, const ImageUpload& right);

} // namespace NGraphics::NBackend

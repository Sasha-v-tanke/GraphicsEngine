#include "image_upload_layout.h"

#include <algorithm>
#include <limits>

#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>

namespace NGraphics::NBackend {
namespace {

struct ImageBlock {
    std::uint32_t Width = 1;
    std::uint32_t Height = 1;
    std::size_t Bytes = 0;
    EImageAspect Aspect = EImageAspect::Color;
};

ImageBlock GetImageBlock(EImageFormat format) {
    switch (format) {
    case EImageFormat::R8_UNORM:
        return {.Bytes = 1};
    case EImageFormat::RG8_UNORM:
        return {.Bytes = 2};
    case EImageFormat::RGBA8_UNORM:
    case EImageFormat::BGRA8_UNORM:
        return {.Bytes = 4};
    case EImageFormat::D32_FLOAT:
        return {.Bytes = 4, .Aspect = EImageAspect::Depth};
    case EImageFormat::BC1_RGBA_UNORM:
        return {.Width = 4, .Height = 4, .Bytes = 8};
    }
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Unsupported image upload format");
}

} // namespace

ImageUploadLayout
ValidateImageUploadLayout(const ImageDescriptor& descriptor, const ImageUploadRegion& region, std::size_t sourceSize) {
    const ImageBlock block = GetImageBlock(descriptor.Format);
    if (descriptor.Extent.Width == 0 || descriptor.Extent.Height == 0 || descriptor.Extent.Depth != 1 ||
        region.MipLevel >= descriptor.MipLevels || region.MipLevel >= 32 ||
        region.ArrayLayer >= descriptor.ArrayLayers || region.Aspect != block.Aspect || region.Width == 0 ||
        region.Height == 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid image upload subresource or extent");
    }
    const std::uint32_t width = std::max(1U, descriptor.Extent.Width >> region.MipLevel);
    const std::uint32_t height = std::max(1U, descriptor.Extent.Height >> region.MipLevel);
    if (region.OffsetX >= width || region.OffsetY >= height || region.Width > width - region.OffsetX ||
        region.Height > height - region.OffsetY ||
        region.OffsetX > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) ||
        region.OffsetY > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image upload box is out of bounds");
    }
    if (region.OffsetX % block.Width != 0 || region.OffsetY % block.Height != 0 ||
        (region.Width % block.Width != 0 && region.Width != width - region.OffsetX) ||
        (region.Height % block.Height != 0 && region.Height != height - region.OffsetY)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image upload box splits a format block");
    }
    const std::size_t columns = (region.Width - 1) / block.Width + 1;
    const std::size_t rows = (region.Height - 1) / block.Height + 1;
    if (region.SourceOffsetBytes > sourceSize || region.SourceOffsetBytes % block.Bytes != 0 ||
        columns > (sourceSize - region.SourceOffsetBytes) / block.Bytes) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid image upload source offset or row size");
    }
    const std::size_t rowBytes = columns * block.Bytes;
    const std::size_t pitch = region.RowPitchBytes == 0 ? rowBytes : region.RowPitchBytes;
    if (pitch < rowBytes || pitch % block.Bytes != 0 ||
        rows - 1 > (sourceSize - region.SourceOffsetBytes - rowBytes) / pitch) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid image upload pitch or source size");
    }
    return {.RowBytes = rowBytes, .RowPitchBytes = pitch, .RowCount = rows, .BlockBytes = block.Bytes};
}

void ValidateImageUploadUsage(const ImageDescriptor& descriptor, EImageUploadUsage usage, bool isInitial) {
    if (usage == EImageUploadUsage::UNDEFINED && isInitial) {
        return;
    }
    ImageUsageFlags required = 0;
    switch (usage) {
    case EImageUploadUsage::UNDEFINED:
        break;
    case EImageUploadUsage::TRANSFER_SOURCE:
        required = ImageUsage(EImageUsage::TransferSource);
        break;
    case EImageUploadUsage::TRANSFER_DESTINATION:
        required = ImageUsage(EImageUsage::TransferDestination);
        break;
    case EImageUploadUsage::SAMPLED:
        required = ImageUsage(EImageUsage::Sampled);
        break;
    case EImageUploadUsage::COLOR_ATTACHMENT:
        if (descriptor.Format != EImageFormat::D32_FLOAT && descriptor.Format != EImageFormat::BC1_RGBA_UNORM) {
            required = ImageUsage(EImageUsage::ColorAttachment);
        }
        break;
    case EImageUploadUsage::DEPTH_ATTACHMENT:
        if (descriptor.Format == EImageFormat::D32_FLOAT) {
            required = ImageUsage(EImageUsage::DepthStencilAttachment);
        }
        break;
    case EImageUploadUsage::COMPUTE_STORAGE_READ:
        required = ImageUsage(EImageUsage::StorageRead);
        break;
    case EImageUploadUsage::COMPUTE_STORAGE_WRITE:
        required = ImageUsage(EImageUsage::StorageWrite);
        break;
    case EImageUploadUsage::COMPUTE_STORAGE_READ_WRITE:
        required = EImageUsage::StorageRead | EImageUsage::StorageWrite;
        break;
    }
    if (required == 0 || (descriptor.Usage & required) != required) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image upload semantic usage is incompatible");
    }
}

bool IsSameImageSubresource(const ImageUploadRegion& left, const ImageUploadRegion& right) noexcept {
    return left.MipLevel == right.MipLevel && left.ArrayLayer == right.ArrayLayer && left.Aspect == right.Aspect;
}

void ValidateImageUploadPair(const ImageUpload& left, const ImageUpload& right) {
    const ImageUploadRegion& a = left.Region;
    const ImageUploadRegion& b = right.Region;
    if (a.OffsetX < b.OffsetX + b.Width && b.OffsetX < a.OffsetX + a.Width && a.OffsetY < b.OffsetY + b.Height &&
        b.OffsetY < a.OffsetY + a.Height) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image upload destination boxes overlap");
    }
    if (left.InitialUsage != right.InitialUsage || left.FinalUsage != right.FinalUsage) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Image upload boxes disagree on subresource usage");
    }
}

} // namespace NGraphics::NBackend

#include "image_loader.h"
#include "image_loader_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stb_image.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <GraphicsEngine/resources/sync_load_failure_guard.h>

namespace NResources {

namespace {

constexpr int RGBA_CHANNELS = 4;

struct StbImageDeleter final {
    void operator()(stbi_uc* pixels) const noexcept {
        stbi_image_free(pixels);
    }
};

[[nodiscard]] std::string
MakeImageErrorMessage(const ResourceIdentity& identity, const std::filesystem::path& path, std::string_view reason) {
    std::string message = "Image resource '" + std::string{identity.GetKey()} + "' at '" + path.string() + "': ";
    message.append(reason);
    return message;
}

[[nodiscard]] std::vector<stbi_uc> ReadImageBytes(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};

    if (!file) {
        return {};
    }

    return {
            std::istreambuf_iterator<char>{file},
            std::istreambuf_iterator<char>{},
    };
}

void FailImageLoad(ResourceManager& resources,
                   ResourceOperation<ImageData> operation,
                   SyncLoadFailureGuard<ImageData>& guard,
                   const ResourceIdentity& identity,
                   const std::filesystem::path& path,
                   std::string_view reason,
                   NCommon::EError code = NCommon::EError::IO_ERROR) {
    try {
        resources.TryFail(operation,
                          NCommon::ErrorInfo{
                                  .Code = code,
                                  .Message = MakeImageErrorMessage(identity, path, reason),
                          });
    } catch (const std::bad_alloc&) {
        // The pre-admission fallback completes a still-current operation without allocating.
        guard.SetFallbackCode(NCommon::EError::OUT_OF_MEMORY);
    } catch (const std::length_error&) {
        guard.SetFallbackCode(NCommon::EError::INVALID_ARGUMENT);
    }
}

std::shared_ptr<ImageData> DecodeImageWithFaultHook(std::span<const std::byte> bytes, SyncLoadFaultHook hook) {
    if (bytes.empty() || !NImageLoaderInternal::CanPassImageByteSizeToStb(bytes.size())) {
        throw std::invalid_argument("empty image or stb_image size limit exceeded");
    }
    int width = 0;
    int height = 0;
    int sourceChannels = 0;
    const int stbInputSize = static_cast<int>(bytes.size());
    stbi_set_flip_vertically_on_load_thread(0);
    std::unique_ptr<stbi_uc, StbImageDeleter> pixels{
            stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()),
                                  stbInputSize,
                                  &width,
                                  &height,
                                  &sourceChannels,
                                  RGBA_CHANNELS),
    };

    if (!pixels || width <= 0 || height <= 0 || sourceChannels <= 0) {
        throw std::invalid_argument("invalid or corrupt image data");
    }

    const auto pixelCount = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    InjectSyncLoadFault(hook, ESyncLoadStep::IMAGE_PIXELS);
    std::vector<std::uint8_t> pixelBytes(pixelCount * RGBA_CHANNELS);
    std::copy_n(pixels.get(), pixelBytes.size(), pixelBytes.begin());

    InjectSyncLoadFault(hook, ESyncLoadStep::IMAGE_PAYLOAD);
    return std::make_shared<ImageData>(static_cast<std::uint32_t>(width),
                                       static_cast<std::uint32_t>(height),
                                       EImagePixelFormat::RGBA8,
                                       std::move(pixelBytes));
}

} // namespace

std::shared_ptr<ImageData> DecodeImage(std::span<const std::byte> bytes) {
    return DecodeImageWithFaultHook(bytes, nullptr);
}

namespace NImageLoaderInternal {

ResourceHandle<ImageData> LoadImageWithFaultHook(ResourceManager& resources,
                                                 ResourceIdentity identity,
                                                 const std::filesystem::path& path,
                                                 SyncLoadFaultHook hook) {
    const ResourceIdentity failureIdentity = identity;
    NCommon::ErrorInfo fallback{
            .Code = NCommon::EError::OUT_OF_MEMORY,
            .Message = "Image load failed",
    };
    const ResourceHandle<ImageData> handle = resources.Request<ImageData>(std::move(identity));
    const auto admitted = resources.TryBeginLoading(handle);
    if (!admitted) {
        return handle;
    }
    const ResourceOperation<ImageData> operation = *admitted;
    SyncLoadFailureGuard guard{resources, operation, std::move(fallback)};

    try {
        std::error_code fileSizeError;
        const std::uintmax_t fileSize = std::filesystem::file_size(path, fileSizeError);

        if (fileSizeError) {
            InjectSyncLoadFault(hook, ESyncLoadStep::IMAGE_FAILURE);
            FailImageLoad(resources, operation, guard, failureIdentity, path, "missing or unreadable image data");
            return handle;
        }

        if (fileSize > static_cast<std::uintmax_t>(std::numeric_limits<int>::max())) {
            FailImageLoad(resources,
                          operation,
                          guard,
                          failureIdentity,
                          path,
                          "image data exceeds stb_image size limit");
            return handle;
        }

        InjectSyncLoadFault(hook, ESyncLoadStep::IMAGE_READ);
        const std::vector<stbi_uc> bytes = ReadImageBytes(path);

        if (bytes.empty()) {
            FailImageLoad(resources, operation, guard, failureIdentity, path, "missing or unreadable image data");
            return handle;
        }

        if (!NImageLoaderInternal::CanPassImageByteSizeToStb(bytes.size())) {
            FailImageLoad(resources,
                          operation,
                          guard,
                          failureIdentity,
                          path,
                          "image data exceeds stb_image size limit");
            return handle;
        }

        resources.PublishReady(operation, DecodeImageWithFaultHook(std::as_bytes(std::span{bytes}), hook));
    } catch (const std::invalid_argument& error) {
        FailImageLoad(resources, operation, guard, failureIdentity, path, error.what());
    } catch (const std::bad_alloc&) {
        // Guard completes the admitted operation using its preallocated fallback.
    } catch (const std::length_error&) {
        guard.SetFallbackCode(NCommon::EError::INVALID_ARGUMENT);
        FailImageLoad(resources,
                      operation,
                      guard,
                      failureIdentity,
                      path,
                      "image size exceeds container limit",
                      NCommon::EError::INVALID_ARGUMENT);
    } catch (...) {
        if (!resources.IsOperationCurrent(operation)) {
            return handle;
        }
        guard.SetFallbackCode(NCommon::EError::UNKNOWN);
        throw;
    }

    return handle;
}

} // namespace NImageLoaderInternal

ResourceHandle<ImageData>
LoadImage(ResourceManager& resources, ResourceIdentity identity, const std::filesystem::path& path) {
    return NImageLoaderInternal::LoadImageWithFaultHook(resources, std::move(identity), path, nullptr);
}

} // namespace NResources

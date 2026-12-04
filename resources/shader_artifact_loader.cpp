#include "shader_artifact_loader.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <GraphicsEngine/resources/shader_artifact_loader_internal.h>
#include <GraphicsEngine/resources/sync_load_failure_guard.h>

namespace NResources {

namespace {

constexpr std::uint32_t SPIR_V_MAGIC = 0x07230203;
constexpr std::size_t SPIR_V_HEADER_WORDS = 5;
constexpr std::uint32_t SPIR_V_VERSION_RESERVED_MASK = 0xFF00'00FF;

[[nodiscard]] std::string
MakeShaderErrorMessage(const ResourceIdentity& identity, const std::filesystem::path& path, std::string_view reason) {
    std::string message = "Shader artifact '" + std::string{identity.GetKey()} + "' at '" + path.string() + "': ";
    message.append(reason);
    return message;
}

[[nodiscard]] std::vector<std::uint32_t> ReadShaderWords(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};

    if (!file) {
        return {};
    }

    const std::vector<char> bytes{
            std::istreambuf_iterator<char>{file},
            std::istreambuf_iterator<char>{},
    };

    if (bytes.empty() || bytes.size() % sizeof(std::uint32_t) != 0) {
        return {};
    }

    std::vector<std::uint32_t> words(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());

    return words;
}

void FailShaderLoad(ResourceManager& resources,
                    ResourceOperation<ShaderArtifact> operation,
                    SyncLoadFailureGuard<ShaderArtifact>& guard,
                    const ResourceIdentity& identity,
                    const std::filesystem::path& path,
                    std::string_view reason,
                    NCommon::EError code = NCommon::EError::IO_ERROR) {
    try {
        resources.TryFail(operation,
                          NCommon::ErrorInfo{
                                  .Code = code,
                                  .Message = MakeShaderErrorMessage(identity, path, reason),
                          });
    } catch (const std::bad_alloc&) {
        guard.SetFallbackCode(NCommon::EError::OUT_OF_MEMORY);
    } catch (const std::length_error&) {
        guard.SetFallbackCode(NCommon::EError::INVALID_ARGUMENT);
    }
}

} // namespace

bool IsValidSpirVArtifact(const std::vector<std::uint32_t>& words) noexcept {
    if (words.size() < SPIR_V_HEADER_WORDS || words[0] != SPIR_V_MAGIC || words[3] == 0 || words[4] != 0) {
        return false;
    }

    const std::uint32_t version = words[1];
    const std::uint32_t major = (version >> 16U) & 0xFFU;

    return (version & SPIR_V_VERSION_RESERVED_MASK) == 0 && major != 0;
}

std::shared_ptr<ShaderArtifact> DecodeShaderArtifact(std::span<const std::byte> bytes, EShaderStage stage) {
    if (bytes.empty() || bytes.size() % sizeof(std::uint32_t) != 0) {
        throw std::invalid_argument("invalid SPIR-V byte size");
    }
    std::vector<std::uint32_t> words(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    if (!IsValidSpirVArtifact(words)) {
        throw std::invalid_argument("invalid SPIR-V artifact");
    }
    return std::make_shared<ShaderArtifact>(stage, std::move(words));
}

namespace NShaderArtifactLoaderInternal {

ResourceHandle<ShaderArtifact> LoadShaderWithFaultHook(ResourceManager& resources,
                                                       ResourceIdentity identity,
                                                       const std::filesystem::path& path,
                                                       EShaderStage stage,
                                                       SyncLoadFaultHook hook) {
    const ResourceIdentity failureIdentity = identity;
    NCommon::ErrorInfo fallback{
            .Code = NCommon::EError::OUT_OF_MEMORY,
            .Message = "Shader load failed",
    };
    const ResourceHandle<ShaderArtifact> handle = resources.Request<ShaderArtifact>(std::move(identity));
    const auto admitted = resources.TryBeginLoading(handle);
    if (!admitted) {
        return handle;
    }
    const ResourceOperation<ShaderArtifact> operation = *admitted;
    SyncLoadFailureGuard guard{resources, operation, std::move(fallback)};

    try {
        InjectSyncLoadFault(hook, ESyncLoadStep::SHADER_READ);
        const std::vector<std::uint32_t> words = ReadShaderWords(path);

        if (words.empty()) {
            InjectSyncLoadFault(hook, ESyncLoadStep::SHADER_FAILURE);
            FailShaderLoad(resources, operation, guard, failureIdentity, path, "missing or unreadable SPIR-V binary");
            return handle;
        }

        if (!IsValidSpirVArtifact(words)) {
            FailShaderLoad(resources, operation, guard, failureIdentity, path, "invalid SPIR-V artifact");
            return handle;
        }

        InjectSyncLoadFault(hook, ESyncLoadStep::SHADER_PAYLOAD);
        resources.PublishReady(operation, std::make_shared<ShaderArtifact>(stage, words));
    } catch (const std::bad_alloc&) {
        // Guard completes the admitted operation using its preallocated fallback.
    } catch (const std::length_error&) {
        guard.SetFallbackCode(NCommon::EError::INVALID_ARGUMENT);
        FailShaderLoad(resources,
                       operation,
                       guard,
                       failureIdentity,
                       path,
                       "shader size exceeds container limit",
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

} // namespace NShaderArtifactLoaderInternal

ResourceHandle<ShaderArtifact> LoadShaderArtifact(ResourceManager& resources,
                                                  ResourceIdentity identity,
                                                  const std::filesystem::path& path,
                                                  EShaderStage stage) {
    return NShaderArtifactLoaderInternal::LoadShaderWithFaultHook(resources, std::move(identity), path, stage, nullptr);
}

} // namespace NResources

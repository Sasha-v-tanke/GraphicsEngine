#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

namespace NAssetPipeline {

inline constexpr std::size_t MAX_PROCESSORS = 64;
inline constexpr std::size_t MAX_IR_BYTES = 256ULL * 1024 * 1024;
inline constexpr std::size_t MAX_SETTINGS_BYTES = 64ULL * 1024;
inline constexpr std::size_t MAX_STAGE_NAME_BYTES = 128;
inline constexpr std::size_t MAX_SCHEMA_NAME_BYTES = 128;
inline constexpr std::size_t MAX_DEPENDENCIES = MAX_PROCESSORS - 1;
inline constexpr std::size_t MAX_DIAGNOSTIC_BYTES = 256;

struct IrType final {
    std::string Name;
    std::string Schema;
    std::uint32_t Version = 0;

    [[nodiscard]] friend bool operator==(const IrType&, const IrType&) = default;
};

// Owns a frozen payload. Create copies or moves into private storage; readers only receive const access.
class IrArtifact final {
public:
    IrArtifact() = default;

    template<typename T>
    [[nodiscard]] static IrArtifact Create(IrType type, T value, std::size_t sizeBytes) {
        static_assert(std::is_copy_constructible_v<T> && !std::is_pointer_v<T> && !std::is_reference_v<T>);
        IrArtifact artifact;
        artifact.m_type = std::move(type);
        artifact.m_sizeBytes = sizeBytes;
        artifact.m_payload = std::make_shared<const T>(std::move(value));
        artifact.m_cppType = typeid(T);
        return artifact;
    }

    template<typename T>
    [[nodiscard]] const T* View() const noexcept {
        if (m_cppType != typeid(T)) {
            return nullptr;
        }
        return static_cast<const T*>(m_payload.get());
    }

    template<typename T>
    [[nodiscard]] std::optional<T> CopyForEdit() const {
        const T* value = View<T>();
        if (value == nullptr) {
            return std::nullopt;
        }
        return *value;
    }

    [[nodiscard]] const IrType& GetType() const noexcept {
        return m_type;
    }
    [[nodiscard]] std::size_t GetSizeBytes() const noexcept {
        return m_sizeBytes;
    }
    [[nodiscard]] bool IsValid() const noexcept {
        return m_payload != nullptr;
    }
    [[nodiscard]] std::type_index GetCppType() const noexcept {
        return m_cppType;
    }

private:
    IrType m_type;
    std::size_t m_sizeBytes = 0;
    std::shared_ptr<const void> m_payload;
    std::type_index m_cppType = typeid(void);
};

struct ProcessorSettings final {
    std::string Schema;
    std::uint32_t Version = 0;
    std::vector<std::byte> Bytes;
};

struct ProcessorDescription final {
    std::string Name;
    std::uint32_t Version = 0;
    IrType Input;
    IrType Output;
    std::string SettingsSchema;
    std::uint32_t SettingsVersion = 0;
    std::vector<std::string> Dependencies;
    std::type_index InputCppType = typeid(void);
    std::type_index OutputCppType = typeid(void);
};

struct Processor final {
    ProcessorDescription Description;
    std::function<std::expected<IrArtifact, std::string>(const IrArtifact&, const ProcessorSettings&)> Run;
};

struct ProcessorRequest final {
    std::string Name;
    std::uint32_t Version = 0;
    ProcessorSettings Settings;
};

enum class EProcessorError {
    INVALID_REGISTRATION,
    MISSING_STAGE,
    MISSING_DEPENDENCY,
    CYCLIC_DEPENDENCY,
    TYPE_MISMATCH,
    PAYLOAD_TYPE_MISMATCH,
    SCHEMA_MISMATCH,
    VERSION_MISMATCH,
    INVALID_SETTINGS,
    EMPTY_ARTIFACT,
    LIMIT_EXCEEDED,
    CALLBACK_FAILED,
    CALLBACK_THREW,
};

struct ProcessorDiagnostic final {
    EProcessorError Code;
    std::string Stage;
    std::string Detail;
};

} // namespace NAssetPipeline

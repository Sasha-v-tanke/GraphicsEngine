#pragma once

#include "GraphicsEngine/asset_pipeline/processing.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace NAssetPipeline {

inline constexpr std::size_t MAX_SOURCE_BYTES = 256ULL * 1024 * 1024;
inline constexpr std::size_t MAX_PROBE_BYTES = 4096;
inline constexpr std::size_t MAX_IMPORTERS = 256;

enum class EOperation {
    IMPORT,
    COOK,
    VALIDATE,
};

enum class EDiagnosticCode {
    INVALID_ARGUMENT,
    INVALID_SOURCE,
    LIMIT_EXCEEDED,
    UNKNOWN_FORMAT,
    AMBIGUOUS_FORMAT,
    UNSUPPORTED_IMPORTER,
    UNSUPPORTED_VERSION,
    UNSUPPORTED_OPERATION,
    IMPORT_FAILED,
    VALIDATION_FAILED,
    COOK_FAILED,
    PUBLICATION_FAILED,
};

struct Diagnostic final {
    EDiagnosticCode Code;
    std::string Detail;

    [[nodiscard]] friend bool operator==(const Diagnostic&, const Diagnostic&) = default;
};

struct ImporterDescription final {
    std::string Name;
    std::uint32_t Version = 1;
    std::vector<std::string> Extensions;
    std::function<bool(std::span<const std::byte>)> Probe;
};

template<typename T>
struct Importer final {
    ImporterDescription Description;
    std::function<std::expected<T, std::string>(std::span<const std::byte>)> Import;
    std::function<std::expected<void, std::string>(const T&)> Validate;
    std::function<std::expected<std::vector<std::byte>, std::string>(const T&)> Cook;
};

struct Selection final {
    std::string Name;
    std::uint32_t Version = 0;
};

struct Result final {
    Selection Importer;
    std::vector<std::byte> Bytes;
};

class ImporterRegistry final {
public:
    [[nodiscard]] std::expected<void, ProcessorDiagnostic> RegisterProcessor(Processor processor);

    // Registration must finish before concurrent calls. Callbacks must be thread-safe and side-effect-free;
    // only the final artifact is returned, after every stage and contract check succeeds.
    [[nodiscard]] std::expected<IrArtifact, ProcessorDiagnostic>
    ExecuteProcessors(const IrArtifact& source, std::span<const ProcessorRequest> requests) const;

    template<typename T>
    [[nodiscard]] std::expected<void, Diagnostic> Register(Importer<T> importer) {
        if (m_entries.size() >= MAX_IMPORTERS || importer.Description.Name.empty() ||
            importer.Description.Version == 0 || !importer.Import ||
            (importer.Description.Extensions.empty() && !importer.Description.Probe)) {
            return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_ARGUMENT, "invalid importer registration"});
        }
        for (const std::string& extension: importer.Description.Extensions) {
            if (extension.size() < 2 || extension.front() != '.' ||
                extension.find_first_not_of(".abcdefghijklmnopqrstuvwxyz0123456789_", 1) != std::string::npos) {
                return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_ARGUMENT, "invalid extension"});
            }
        }
        for (const std::unique_ptr<EntryBase>& entry: m_entries) {
            if (entry->Description.Name == importer.Description.Name &&
                entry->Description.Version == importer.Description.Version) {
                return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_ARGUMENT, "duplicate importer version"});
            }
        }
        m_entries.push_back(std::make_unique<Entry<T>>(std::move(importer)));
        return {};
    }

    // Finish registration before Execute. Concurrent Execute calls require callbacks and all
    // captured state to be thread-safe and alive until those calls complete.
    [[nodiscard]] std::expected<Result, Diagnostic> Execute(std::string_view extension,
                                                            std::span<const std::byte> source,
                                                            EOperation operation,
                                                            const Selection& requested = {}) const;

private:
    struct EntryBase {
        explicit EntryBase(ImporterDescription description)
            : Description(std::move(description)) {
        }
        virtual ~EntryBase() = default;
        [[nodiscard]] virtual std::expected<std::vector<std::byte>, Diagnostic> Run(std::span<const std::byte> source,
                                                                                    EOperation operation) const = 0;
        ImporterDescription Description;
    };

    template<typename T>
    struct Entry final: EntryBase {
        explicit Entry(Importer<T> value)
            : EntryBase(value.Description)
            , Value(std::move(value)) {
        }

        [[nodiscard]] std::expected<std::vector<std::byte>, Diagnostic> Run(std::span<const std::byte> source,
                                                                            EOperation operation) const override {
            EDiagnosticCode stage = EDiagnosticCode::IMPORT_FAILED;
            try {
                std::expected<T, std::string> imported = Value.Import(source);
                if (!imported) {
                    return std::unexpected(Diagnostic{stage, imported.error()});
                }
                if (operation == EOperation::IMPORT) {
                    return std::vector<std::byte>{};
                }
                if (!Value.Validate) {
                    return std::unexpected(Diagnostic{EDiagnosticCode::UNSUPPORTED_OPERATION, "validator unavailable"});
                }
                stage = EDiagnosticCode::VALIDATION_FAILED;
                std::expected<void, std::string> validated = Value.Validate(*imported);
                if (!validated) {
                    return std::unexpected(Diagnostic{stage, validated.error()});
                }
                if (operation == EOperation::VALIDATE) {
                    return std::vector<std::byte>{};
                }
                if (!Value.Cook) {
                    return std::unexpected(Diagnostic{EDiagnosticCode::UNSUPPORTED_OPERATION, "cooker unavailable"});
                }
                stage = EDiagnosticCode::COOK_FAILED;
                std::expected<std::vector<std::byte>, std::string> cooked = Value.Cook(*imported);
                if (!cooked) {
                    return std::unexpected(Diagnostic{stage, cooked.error()});
                }
                return std::move(*cooked);
            } catch (...) {
                return std::unexpected(Diagnostic{stage, "importer callback threw"});
            }
        }

        Importer<T> Value;
    };

    std::vector<std::unique_ptr<EntryBase>> m_entries;
    std::vector<Processor> m_processors;
};

[[nodiscard]] std::string_view DiagnosticName(EDiagnosticCode code) noexcept;

} // namespace NAssetPipeline

#include "importer.h"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>
#include <vector>

namespace NAssetPipeline {

std::expected<Result, Diagnostic> ImporterRegistry::Execute(std::string_view extension,
                                                            std::span<const std::byte> source,
                                                            EOperation operation,
                                                            const Selection& requested) const {
    if (source.size() > MAX_SOURCE_BYTES) {
        return std::unexpected(Diagnostic{EDiagnosticCode::LIMIT_EXCEEDED, "source exceeds limit"});
    }
    if (requested.Name.empty() && requested.Version != 0) {
        return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_ARGUMENT, "version requires importer"});
    }
    try {
        const std::span<const std::byte> prefix = source.first(std::min(source.size(), MAX_PROBE_BYTES));
        std::vector<const EntryBase*> extensionMatches;
        std::vector<const EntryBase*> probeMatches;
        bool hasNamedImporter = false;
        bool hasNamedVersion = false;
        for (const std::unique_ptr<EntryBase>& entry: m_entries) {
            if (!requested.Name.empty()) {
                if (entry->Description.Name != requested.Name) {
                    continue;
                }
                hasNamedImporter = true;
                if (requested.Version != 0 && entry->Description.Version != requested.Version) {
                    continue;
                }
                hasNamedVersion = true;
            }
            if (std::ranges::find(entry->Description.Extensions, extension) != entry->Description.Extensions.end()) {
                extensionMatches.push_back(entry.get());
            }
            if (entry->Description.Probe && entry->Description.Probe(prefix)) {
                probeMatches.push_back(entry.get());
            }
        }
        if (!requested.Name.empty() && !hasNamedImporter) {
            return std::unexpected(Diagnostic{EDiagnosticCode::UNSUPPORTED_IMPORTER, requested.Name});
        }
        if (!requested.Name.empty() && !hasNamedVersion) {
            return std::unexpected(Diagnostic{EDiagnosticCode::UNSUPPORTED_VERSION, requested.Name});
        }
        std::vector<const EntryBase*> matching = extensionMatches.empty() ? probeMatches : extensionMatches;
        if (extensionMatches.size() > 1) {
            std::vector<const EntryBase*> probedExtensions;
            for (const EntryBase* entry: extensionMatches) {
                if (std::ranges::find(probeMatches, entry) != probeMatches.end()) {
                    probedExtensions.push_back(entry);
                }
            }
            if (!probedExtensions.empty()) {
                matching = std::move(probedExtensions);
            }
        }
        if (matching.empty()) {
            return std::unexpected(Diagnostic{EDiagnosticCode::UNKNOWN_FORMAT, std::string(extension)});
        }
        if (matching.size() != 1) {
            return std::unexpected(Diagnostic{EDiagnosticCode::AMBIGUOUS_FORMAT, std::string(extension)});
        }
        const EntryBase& selected = *matching.front();
        std::expected<std::vector<std::byte>, Diagnostic> bytes = selected.Run(source, operation);
        if (!bytes) {
            return std::unexpected(std::move(bytes.error()));
        }
        return Result{{selected.Description.Name, selected.Description.Version}, std::move(*bytes)};
    } catch (const std::exception&) {
        return std::unexpected(Diagnostic{EDiagnosticCode::IMPORT_FAILED, "importer probe threw"});
    }
}

std::string_view DiagnosticName(EDiagnosticCode code) noexcept {
    switch (code) {
    case EDiagnosticCode::INVALID_ARGUMENT:
        return "invalid_argument";
    case EDiagnosticCode::INVALID_SOURCE:
        return "invalid_source";
    case EDiagnosticCode::LIMIT_EXCEEDED:
        return "limit_exceeded";
    case EDiagnosticCode::UNKNOWN_FORMAT:
        return "unknown_format";
    case EDiagnosticCode::AMBIGUOUS_FORMAT:
        return "ambiguous_format";
    case EDiagnosticCode::UNSUPPORTED_IMPORTER:
        return "unsupported_importer";
    case EDiagnosticCode::UNSUPPORTED_VERSION:
        return "unsupported_version";
    case EDiagnosticCode::UNSUPPORTED_OPERATION:
        return "unsupported_operation";
    case EDiagnosticCode::IMPORT_FAILED:
        return "import_failed";
    case EDiagnosticCode::VALIDATION_FAILED:
        return "validation_failed";
    case EDiagnosticCode::COOK_FAILED:
        return "cook_failed";
    case EDiagnosticCode::PUBLICATION_FAILED:
        return "publication_failed";
    }
    return "unknown";
}

} // namespace NAssetPipeline

#include "cli.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace NAssetPipeline {
namespace {

void WriteDiagnostic(std::ostream& stream, const Diagnostic& diagnostic) {
    stream << DiagnosticName(diagnostic.Code) << ':';
    for (char character: diagnostic.Detail) {
        if (character == '\n' || character == '\r') {
            stream << ' ';
        } else {
            stream << character;
        }
    }
    stream << '\n';
}

std::expected<std::vector<std::byte>, Diagnostic> ReadSource(const std::filesystem::path& path) {
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status)) {
        return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_SOURCE, "source must be a regular file"});
    }
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_SOURCE, "cannot size source"});
    }
    if (size > MAX_SOURCE_BYTES) {
        return std::unexpected(Diagnostic{EDiagnosticCode::LIMIT_EXCEEDED, "source exceeds limit"});
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_SOURCE, "cannot open source"});
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!bytes.empty()) {
        input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    if (input.gcount() != static_cast<std::streamsize>(bytes.size()) || input.peek() != std::char_traits<char>::eof()) {
        return std::unexpected(Diagnostic{EDiagnosticCode::INVALID_SOURCE, "source changed while reading"});
    }
    return bytes;
}

std::expected<void, Diagnostic> Publish(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    const std::filesystem::path directory = path.has_parent_path() ? path.parent_path() : ".";
    std::string pattern = (directory / (path.filename().string() + ".tmp.XXXXXX")).string();
    const int descriptor = mkstemp(pattern.data());
    if (descriptor < 0) {
        return std::unexpected(Diagnostic{EDiagnosticCode::PUBLICATION_FAILED, "cannot create temporary output"});
    }
    bool success = true;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t count = write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count <= 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    if (success && fsync(descriptor) != 0) {
        success = false;
    }
    if (close(descriptor) != 0) {
        success = false;
    }
    if (success) {
        std::error_code error;
        std::filesystem::rename(pattern, path, error);
        success = !error;
    }
    if (!success) {
        unlink(pattern.c_str());
        return std::unexpected(Diagnostic{EDiagnosticCode::PUBLICATION_FAILED, "cannot publish output"});
    }
    return {};
}

} // namespace

int RunCli(std::span<const std::string_view> arguments,
           const ImporterRegistry& registry,
           std::ostream& output,
           std::ostream& errors) {
    if (arguments.size() == 1 && (arguments.front() == "--help" || arguments.front() == "help")) {
        output << "Usage: graphics-engine-assets <import|cook|validate> SOURCE [--importer NAME] "
                  "[--version N] [--output FILE]\n";
        return 0;
    }
    if (arguments.size() < 2) {
        WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "command and source required"});
        return 2;
    }
    EOperation operation;
    if (arguments[0] == "import") {
        operation = EOperation::IMPORT;
    } else if (arguments[0] == "cook") {
        operation = EOperation::COOK;
    } else if (arguments[0] == "validate") {
        operation = EOperation::VALIDATE;
    } else {
        WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "unknown command"});
        return 2;
    }
    const std::filesystem::path source{arguments[1]};
    Selection selection;
    std::filesystem::path destination;
    bool hasImporter = false;
    bool hasVersion = false;
    bool hasOutput = false;
    for (std::size_t index = 2; index < arguments.size(); index += 2) {
        if (index + 1 >= arguments.size()) {
            WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "option requires value"});
            return 2;
        }
        if (arguments[index + 1].empty()) {
            WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "option value is empty"});
            return 2;
        }
        if (arguments[index] == "--importer" && !hasImporter) {
            hasImporter = true;
            selection.Name = arguments[index + 1];
        } else if (arguments[index] == "--version" && !hasVersion) {
            hasVersion = true;
            const std::string_view value = arguments[index + 1];
            const std::from_chars_result parsed =
                    std::from_chars(value.data(), value.data() + value.size(), selection.Version);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || selection.Version == 0) {
                WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "invalid version"});
                return 2;
            }
        } else if (arguments[index] == "--output" && !hasOutput) {
            hasOutput = true;
            destination = arguments[index + 1];
        } else {
            WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "unknown or duplicate option"});
            return 2;
        }
    }
    if (source.empty() || (hasVersion && !hasImporter) || (operation == EOperation::COOK) != hasOutput) {
        WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "invalid source, version or output"});
        return 2;
    }
    std::error_code error;
    if (!destination.empty() && std::filesystem::equivalent(source, destination, error)) {
        WriteDiagnostic(errors, {EDiagnosticCode::INVALID_ARGUMENT, "source and output are the same file"});
        return 2;
    }
    std::expected<std::vector<std::byte>, Diagnostic> bytes = ReadSource(source);
    if (!bytes) {
        WriteDiagnostic(errors, bytes.error());
        return 3;
    }
    std::string extension = source.extension().string();
    std::ranges::transform(extension, extension.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    std::expected<Result, Diagnostic> result = registry.Execute(extension, *bytes, operation, selection);
    if (!result) {
        WriteDiagnostic(errors, result.error());
        return 3;
    }
    if (operation == EOperation::COOK) {
        std::expected<void, Diagnostic> published = Publish(destination, result->Bytes);
        if (!published) {
            WriteDiagnostic(errors, published.error());
            return 4;
        }
    }
    output << "ok:" << result->Importer.Name << ':' << result->Importer.Version << '\n';
    return 0;
}

} // namespace NAssetPipeline

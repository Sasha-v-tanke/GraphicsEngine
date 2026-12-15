#include "GraphicsEngine/asset_pipeline/cli.h"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using NAssetPipeline::EDiagnosticCode;
using NAssetPipeline::EOperation;
using NAssetPipeline::Importer;
using NAssetPipeline::ImporterRegistry;
using NAssetPipeline::Selection;

template<typename T>
void Check(T&& value) {
    if (!static_cast<bool>(value)) {
        throw std::runtime_error{"asset pipeline test failed"};
    }
}

Importer<std::string> MakeImporter(const std::string& name, const std::string& extension, char marker) {
    Importer<std::string> importer;
    importer.Description.Name = name;
    importer.Description.Extensions = {extension};
    importer.Description.Probe = [marker](std::span<const std::byte> source) {
        return !source.empty() && source.front() == static_cast<std::byte>(marker);
    };
    importer.Import = [](std::span<const std::byte> source) -> std::expected<std::string, std::string> {
        if (source.empty()) {
            return std::unexpected("empty source");
        }
        return std::string(reinterpret_cast<const char*>(source.data()), source.size());
    };
    importer.Validate = [](const std::string& value) -> std::expected<void, std::string> {
        if (value.size() < 2) {
            return std::unexpected("too short");
        }
        return {};
    };
    importer.Cook = [](const std::string& value) -> std::expected<std::vector<std::byte>, std::string> {
        std::vector<std::byte> bytes;
        for (char character: value) {
            bytes.push_back(static_cast<std::byte>(character));
        }
        return bytes;
    };
    return importer;
}

} // namespace

int main() {
    ImporterRegistry registry;
    Check(registry.Register(MakeImporter("first", ".one", 'A')));
    Check(registry.Register(MakeImporter("second", ".two", 'B')));
    Check(!registry.Register(MakeImporter("first", ".one", 'A')));
    const std::vector<std::byte> source{std::byte{'A'}, std::byte{'B'}};
    Check(registry.Execute(".one", source, EOperation::IMPORT)->Importer.Name == "first");
    Check(registry.Execute(".two", source, EOperation::IMPORT)->Importer.Name == "second");
    Check(registry.Execute(".unknown", source, EOperation::IMPORT)->Importer.Name == "first");
    Check(registry.Execute(".missing", {}, EOperation::IMPORT).error().Code == EDiagnosticCode::UNKNOWN_FORMAT);
    Check(registry.Execute(".one", source, EOperation::IMPORT, Selection{"none", 1}).error().Code ==
          EDiagnosticCode::UNSUPPORTED_IMPORTER);
    Check(registry.Execute(".one", source, EOperation::IMPORT, Selection{"first", 2}).error().Code ==
          EDiagnosticCode::UNSUPPORTED_VERSION);
    Check(registry.Execute(".one", std::span(source).first(1), EOperation::VALIDATE).error().Code ==
          EDiagnosticCode::VALIDATION_FAILED);
    Check(registry.Execute(".one", {}, EOperation::IMPORT).error().Code == EDiagnosticCode::IMPORT_FAILED);
    Check(registry.Execute(".one", source, EOperation::COOK)->Bytes == source);

    ImporterRegistry failingRegistry;
    Importer<std::string> failingImporter = MakeImporter("failing", ".fail", 'F');
    failingImporter.Cook = [](const std::string&) -> std::expected<std::vector<std::byte>, std::string> {
        throw std::runtime_error{"cook exception"};
    };
    Check(failingRegistry.Register(std::move(failingImporter)));
    const std::expected<NAssetPipeline::Result, NAssetPipeline::Diagnostic> failedCook =
            failingRegistry.Execute(".fail", source, EOperation::COOK);
    Check(!failedCook);
    Check(failedCook.error().Code == EDiagnosticCode::COOK_FAILED);
    Check(failedCook.error().Detail == "importer callback threw");

    ImporterRegistry sharedExtension;
    Check(sharedExtension.Register(MakeImporter("a", ".shared", 'A')));
    Check(sharedExtension.Register(MakeImporter("b", ".shared", 'B')));
    Check(sharedExtension.Execute(".shared", source, EOperation::IMPORT)->Importer.Name == "a");
    const std::vector<std::byte> noProbe{std::byte{'X'}, std::byte{'Y'}};
    Check(sharedExtension.Execute(".shared", noProbe, EOperation::IMPORT).error().Code ==
          EDiagnosticCode::AMBIGUOUS_FORMAT);

    const std::filesystem::path root = std::filesystem::temp_directory_path() / "graphics-engine-pipeline-test";
    std::filesystem::create_directories(root);
    const std::filesystem::path input = root / "input.one";
    const std::filesystem::path output = root / "result.bin";
    std::ofstream(input, std::ios::binary) << "AB";
    std::ostringstream standardOutput;
    std::ostringstream errors;
    const std::vector<std::string_view> help{"--help"};
    Check(NAssetPipeline::RunCli(help, registry, standardOutput, errors) == 0);
    Check(standardOutput.str().find("Usage:") != std::string::npos);
    const std::string inputName = input.string();
    const std::string outputName = output.string();
    const std::vector<std::string_view> import{"import", inputName};
    Check(NAssetPipeline::RunCli(import, registry, standardOutput, errors) == 0);
    const std::vector<std::string_view> validate{"validate", inputName};
    Check(NAssetPipeline::RunCli(validate, registry, standardOutput, errors) == 0);
    const std::vector<std::string_view> cook{"cook", inputName, "--output", outputName};
    Check(NAssetPipeline::RunCli(cook, registry, standardOutput, errors) == 0);
    Check(std::filesystem::file_size(output) == 2);
    const std::vector<std::string_view>
            badVersion{"cook", inputName, "--importer", "first", "--version", "9", "--output", outputName};
    Check(NAssetPipeline::RunCli(badVersion, registry, standardOutput, errors) == 3);
    Check(std::filesystem::file_size(output) == 2);
    const std::vector<std::string_view> badOutput{"cook", inputName, "--output", "/no-such-directory/result.bin"};
    Check(NAssetPipeline::RunCli(badOutput, registry, standardOutput, errors) == 4);
    const std::filesystem::path unknown = root / "input.unknown";
    std::ofstream(unknown, std::ios::binary) << "XY";
    const std::string unknownName = unknown.string();
    const std::vector<std::string_view> unknownFormat{"validate", unknownName};
    Check(NAssetPipeline::RunCli(unknownFormat, registry, standardOutput, errors) == 3);
    Check(errors.str().find("unknown_format:") != std::string::npos);
    const std::vector<std::string_view> badCommand{"invalid", inputName};
    Check(NAssetPipeline::RunCli(badCommand, registry, standardOutput, errors) == 2);
    std::filesystem::remove_all(root);
}

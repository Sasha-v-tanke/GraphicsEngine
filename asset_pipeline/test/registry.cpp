#include <atomic>
#include <barrier>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <source_location>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <GraphicsEngine/asset_pipeline/cli.h>

namespace {

using NAssetPipeline::EDiagnosticCode;
using NAssetPipeline::EOperation;
using NAssetPipeline::Importer;
using NAssetPipeline::ImporterRegistry;
using NAssetPipeline::Selection;

template<typename T>
void Check(T&& value, std::source_location location = std::source_location::current()) {
    if (!static_cast<bool>(value)) {
        throw std::runtime_error{"asset pipeline test failed at line " + std::to_string(location.line())};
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

bool ThrowProbe(std::span<const std::byte>) {
    throw 1;
}

std::expected<std::string, std::string> ThrowImport(std::span<const std::byte>) {
    throw 2;
}

std::expected<void, std::string> ThrowValidate(const std::string&) {
    throw 3;
}

std::expected<std::vector<std::byte>, std::string> ThrowCook(const std::string&) {
    throw 4;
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

    ImporterRegistry callbackErrors;
    Importer<std::string> probeThrows = MakeImporter("probe", ".probe", 'P');
    probeThrows.Description.Probe = ThrowProbe;
    Check(callbackErrors.Register(std::move(probeThrows)));
    Importer<std::string> importThrows = MakeImporter("import", ".import", 'I');
    importThrows.Import = ThrowImport;
    Check(callbackErrors.Register(std::move(importThrows)));
    Importer<std::string> validateThrows = MakeImporter("validate", ".validate", 'V');
    validateThrows.Validate = ThrowValidate;
    Check(callbackErrors.Register(std::move(validateThrows)));
    Importer<std::string> cookThrows = MakeImporter("cook", ".cook", 'C');
    cookThrows.Cook = ThrowCook;
    Check(callbackErrors.Register(std::move(cookThrows)));
    Check(callbackErrors.Execute(".none", source, EOperation::IMPORT).error() ==
          NAssetPipeline::Diagnostic{EDiagnosticCode::IMPORT_FAILED, "importer probe threw"});
    Check(callbackErrors.Execute(".import", source, EOperation::IMPORT).error() ==
          NAssetPipeline::Diagnostic{EDiagnosticCode::IMPORT_FAILED, "importer callback threw"});
    Check(callbackErrors.Execute(".validate", source, EOperation::VALIDATE).error() ==
          NAssetPipeline::Diagnostic{EDiagnosticCode::VALIDATION_FAILED, "importer callback threw"});
    Check(callbackErrors.Execute(".cook", source, EOperation::COOK).error() ==
          NAssetPipeline::Diagnostic{EDiagnosticCode::COOK_FAILED, "importer callback threw"});

    std::atomic<int> probes{0};
    std::atomic<int> cooks{0};
    std::atomic_bool concurrentSuccess{true};
    Importer<std::string> threadSafeImporter = MakeImporter("parallel", ".parallel", 'A');
    threadSafeImporter.Description.Probe = [&probes](std::span<const std::byte>) {
        probes.fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    threadSafeImporter.Cook = [&cooks](const std::string&) -> std::expected<std::vector<std::byte>, std::string> {
        cooks.fetch_add(1, std::memory_order_relaxed);
        return std::vector<std::byte>{std::byte{'A'}, std::byte{'B'}};
    };
    ImporterRegistry concurrentRegistry;
    Check(concurrentRegistry.Register(std::move(threadSafeImporter)));
    std::barrier start{5};
    std::vector<std::jthread> workers;
    workers.reserve(4);
    for (int worker = 0; worker < 4; ++worker) {
        workers.emplace_back([&] {
            start.arrive_and_wait();
            for (int iteration = 0; iteration < 50; ++iteration) {
                const std::expected<NAssetPipeline::Result, NAssetPipeline::Diagnostic> result =
                        concurrentRegistry.Execute(".unknown", source, EOperation::COOK);
                if (!result || result->Bytes != source) {
                    concurrentSuccess.store(false, std::memory_order_relaxed);
                }
            }
        });
    }
    start.arrive_and_wait();
    workers.clear();
    Check(concurrentSuccess.load(std::memory_order_relaxed));
    Check(probes.load(std::memory_order_relaxed) == 200);
    Check(cooks.load(std::memory_order_relaxed) == 200);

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
    std::filesystem::remove_all(root);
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
    const std::filesystem::path failingInput = root / "input.fail";
    std::ofstream(failingInput, std::ios::binary) << "AB";
    const std::string failingName = failingInput.string();
    const std::vector<std::string_view> failingCook{"cook", failingName, "--output", outputName};
    Check(NAssetPipeline::RunCli(failingCook, failingRegistry, standardOutput, errors) == 3);
    Check(errors.str().find("cook_failed:importer callback threw") != std::string::npos);
    std::ifstream retained(output, std::ios::binary);
    std::string retainedBytes(2, '\0');
    retained.read(retainedBytes.data(), static_cast<std::streamsize>(retainedBytes.size()));
    Check(retainedBytes == "AB");
    Check(retained.peek() == std::char_traits<char>::eof());
    for (const std::filesystem::directory_entry& entry: std::filesystem::directory_iterator(root)) {
        Check(!entry.path().filename().string().starts_with("result.bin.tmp."));
    }
    const std::string missingOutput = (root / "missing" / "result.bin").string();
    const std::vector<std::string_view> badOutput{"cook", inputName, "--output", missingOutput};
    Check(NAssetPipeline::RunCli(badOutput, registry, standardOutput, errors) == 4);
    const std::filesystem::path unknown = root / "input.unknown";
    std::ofstream(unknown, std::ios::binary) << "XY";
    const std::string unknownName = unknown.string();
    const std::vector<std::string_view> unknownFormat{"validate", unknownName};
    Check(NAssetPipeline::RunCli(unknownFormat, registry, standardOutput, errors) == 3);
    Check(errors.str().find("unknown_format:") != std::string::npos);
    const std::vector<std::string_view> badCommand{"invalid", inputName};
    Check(NAssetPipeline::RunCli(badCommand, registry, standardOutput, errors) == 2);
    const auto expectUsage = [&](std::vector<std::string_view> arguments) {
        Check(NAssetPipeline::RunCli(arguments, registry, standardOutput, errors) == 2);
    };
    expectUsage({"import", ""});
    expectUsage({"import", inputName, "--importer", ""});
    expectUsage({"import", inputName, "--importer", "", "--importer", "first"});
    expectUsage({"import", inputName, "--importer", "first", "--importer", "second"});
    expectUsage({"validate", inputName, "--version", ""});
    expectUsage({"validate", inputName, "--importer", "first", "--version", "1", "--version", "1"});
    expectUsage({"cook", inputName, "--output", ""});
    expectUsage({"cook", inputName, "--output", "", "--output", outputName});
    expectUsage({"cook", inputName, "--output", outputName, "--output", outputName});
    std::filesystem::remove_all(root);
}

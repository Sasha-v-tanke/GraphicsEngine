#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <typeinfo>
#include <utility>
#include <vector>

#include <GraphicsEngine/asset_pipeline/importer.h>
#include <GraphicsEngine/asset_pipeline/processing.h>

int main() {
    NAssetPipeline::Importer<std::string> importer;
    importer.Description.Name = "consumer";
    importer.Description.Extensions = {".fixture"};
    importer.Import = [](std::span<const std::byte> bytes) -> std::expected<std::string, std::string> {
        if (bytes.empty()) {
            return std::unexpected("empty source");
        }
        return "ok";
    };
    NAssetPipeline::ImporterRegistry registry;
    if (!registry.Register(std::move(importer))) {
        return 1;
    }
    const std::vector<std::byte> source{std::byte{'x'}};
    const std::expected<NAssetPipeline::Result, NAssetPipeline::Diagnostic> result =
            registry.Execute(".fixture", source, NAssetPipeline::EOperation::IMPORT);
    if (!result || result->Importer.Name != "consumer") {
        return 1;
    }
    NAssetPipeline::Processor processor;
    processor.Description = {"increment", 1, {"number", "fixture", 1}, {"number", "fixture", 1}, "settings", 1, {}};
    processor.Description.InputCppType = typeid(int);
    processor.Description.OutputCppType = typeid(int);
    processor.Run = [](const NAssetPipeline::IrArtifact& input, const NAssetPipeline::ProcessorSettings&) {
        return std::expected<NAssetPipeline::IrArtifact, std::string>{
                NAssetPipeline::IrArtifact::Create({"number", "fixture", 1}, *input.View<int>() + 1, sizeof(int))};
    };
    if (!registry.RegisterProcessor(std::move(processor))) {
        return 1;
    }
    const NAssetPipeline::IrArtifact initial =
            NAssetPipeline::IrArtifact::Create({"number", "fixture", 1}, 4, sizeof(int));
    const std::vector<NAssetPipeline::ProcessorRequest> requests{{"increment", 1, {"settings", 1, {}}}};
    const std::expected<NAssetPipeline::IrArtifact, NAssetPipeline::ProcessorDiagnostic> processed =
            registry.ExecuteProcessors(initial, requests);
    return processed && *processed->View<int>() == 5 && *initial.View<int>() == 4 ? 0 : 1;
}

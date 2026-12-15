#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <GraphicsEngine/asset_pipeline/importer.h>

int main() {
    NAssetPipeline::Importer<std::string> importer;
    importer.Description.Name = "consumer";
    importer.Description.Extensions = {".fixture"};
    importer.Import = [](std::span<const std::byte>) -> std::expected<std::string, std::string> { return "ok"; };
    NAssetPipeline::ImporterRegistry registry;
    if (!registry.Register(std::move(importer))) {
        return 1;
    }
    const std::vector<std::byte> source{std::byte{'x'}};
    const std::expected<NAssetPipeline::Result, NAssetPipeline::Diagnostic> result =
            registry.Execute(".fixture", source, NAssetPipeline::EOperation::IMPORT);
    return result && result->Importer.Name == "consumer" ? 0 : 1;
}

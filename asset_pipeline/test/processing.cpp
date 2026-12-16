#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <GraphicsEngine/asset_pipeline/importer.h>

namespace {

void Check(bool condition) {
    if (!condition) {
        std::abort();
    }
}

NAssetPipeline::IrType Type(std::string name) {
    return {std::move(name), "fixture", 1};
}

NAssetPipeline::Processor MakeStage(const std::string& name,
                                    std::string input,
                                    const std::string& output,
                                    std::vector<std::string> dependencies,
                                    std::vector<std::string>& log) {
    NAssetPipeline::Processor processor;
    processor.Description = {name, 1, Type(std::move(input)), Type(output), "settings", 1, std::move(dependencies)};
    processor.Run = [name, output, &log](const NAssetPipeline::IrArtifact& artifact,
                                         const NAssetPipeline::ProcessorSettings&) {
        log.push_back(name);
        return std::expected<NAssetPipeline::IrArtifact, std::string>{
                NAssetPipeline::IrArtifact::Create(Type(output), *artifact.View<int>() + 1, sizeof(int))};
    };
    return processor;
}

NAssetPipeline::ProcessorRequest Request(std::string name) {
    return {std::move(name), 1, {"settings", 1, {}}};
}

} // namespace

int main() {
    using NAssetPipeline::EProcessorError;
    using NAssetPipeline::ImporterRegistry;
    using NAssetPipeline::IrArtifact;
    using NAssetPipeline::ProcessorRequest;

    std::vector<std::string> log;
    ImporterRegistry registry;
    Check(registry.RegisterProcessor(MakeStage("third", "second", "third", {"second"}, log)).has_value());
    Check(registry.RegisterProcessor(MakeStage("first", "source", "first", {}, log)).has_value());
    Check(registry.RegisterProcessor(MakeStage("second", "first", "second", {"first"}, log)).has_value());
    const IrArtifact source = IrArtifact::Create(Type("source"), 1, sizeof(int));
    std::optional<int> edited = source.CopyForEdit<int>();
    Check(edited.has_value());
    *edited = 9;
    Check(*source.View<int>() == 1);
    Check(!source.CopyForEdit<std::string>());
    const std::vector<ProcessorRequest> requests{Request("third"), Request("second"), Request("first")};
    const std::expected<IrArtifact, NAssetPipeline::ProcessorDiagnostic> result =
            registry.ExecuteProcessors(source, requests);
    Check(result && *result->View<int>() == 4);
    Check(log == std::vector<std::string>({"first", "second", "third"}));
    Check(*source.View<int>() == 1);
    log.clear();
    Check(registry.ExecuteProcessors(source, requests).has_value());
    Check(log == std::vector<std::string>({"first", "second", "third"}));
    Check(registry.ExecuteProcessors(IrArtifact::Create(Type("wrong"), 1, sizeof(int)), requests).error().Code ==
          EProcessorError::TYPE_MISMATCH);
    Check(registry.ExecuteProcessors(IrArtifact::Create({"source", "wrong", 1}, 1, sizeof(int)), requests)
                  .error()
                  .Code == EProcessorError::SCHEMA_MISMATCH);
    Check(registry.ExecuteProcessors(IrArtifact::Create({"source", "fixture", 2}, 1, sizeof(int)), requests)
                  .error()
                  .Code == EProcessorError::VERSION_MISMATCH);
    Check(registry.ExecuteProcessors(IrArtifact{}, requests).error().Code == EProcessorError::EMPTY_ARTIFACT);
    Check(registry.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("absent")}).error().Code ==
          EProcessorError::MISSING_STAGE);
    Check(registry.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("third")}).error().Code ==
          EProcessorError::MISSING_DEPENDENCY);
    ProcessorRequest badVersion = Request("first");
    badVersion.Version = 2;
    Check(registry.ExecuteProcessors(source, std::vector<ProcessorRequest>{badVersion}).error().Code ==
          EProcessorError::VERSION_MISMATCH);
    ProcessorRequest badSettings = Request("first");
    badSettings.Settings.Version = 2;
    Check(registry.ExecuteProcessors(source, std::vector<ProcessorRequest>{badSettings}).error().Code ==
          EProcessorError::INVALID_SETTINGS);
    ImporterRegistry throwsRegistry;
    NAssetPipeline::Processor throwsStage = MakeStage("first", "source", "first", {}, log);
    throwsStage.Run = [](const IrArtifact&,
                         const NAssetPipeline::ProcessorSettings&) -> std::expected<IrArtifact, std::string> {
        throw std::runtime_error("failure");
    };
    Check(throwsRegistry.RegisterProcessor(std::move(throwsStage)).has_value());
    Check(throwsRegistry.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("first")}).error().Code ==
          EProcessorError::CALLBACK_THREW);
    ImporterRegistry emptyRegistry;
    NAssetPipeline::Processor emptyStage = MakeStage("first", "source", "first", {}, log);
    emptyStage.Run = [](const IrArtifact&, const NAssetPipeline::ProcessorSettings&) {
        return std::expected<IrArtifact, std::string>{IrArtifact{}};
    };
    Check(emptyRegistry.RegisterProcessor(std::move(emptyStage)).has_value());
    Check(emptyRegistry.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("first")}).error().Code ==
          EProcessorError::EMPTY_ARTIFACT);
    ImporterRegistry wrongOutput;
    NAssetPipeline::Processor wrongStage = MakeStage("first", "source", "first", {}, log);
    wrongStage.Run = [](const IrArtifact&, const NAssetPipeline::ProcessorSettings&) {
        return std::expected<IrArtifact, std::string>{IrArtifact::Create({"first", "other", 1}, 2, sizeof(int))};
    };
    Check(wrongOutput.RegisterProcessor(std::move(wrongStage)).has_value());
    Check(wrongOutput.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("first")}).error().Code ==
          EProcessorError::SCHEMA_MISMATCH);
    ImporterRegistry failedOutput;
    NAssetPipeline::Processor failedStage = MakeStage("first", "source", "first", {}, log);
    failedStage.Run = [](const IrArtifact&, const NAssetPipeline::ProcessorSettings&) {
        return std::expected<IrArtifact, std::string>{std::unexpected("failed")};
    };
    Check(failedOutput.RegisterProcessor(std::move(failedStage)).has_value());
    Check(failedOutput.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("first")}).error().Code ==
          EProcessorError::CALLBACK_FAILED);
    ImporterRegistry ordered;
    Check(ordered.RegisterProcessor(MakeStage("beta", "source", "source", {}, log)).has_value());
    Check(ordered.RegisterProcessor(MakeStage("alpha", "source", "source", {}, log)).has_value());
    log.clear();
    Check(ordered.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("beta"), Request("alpha")})
                  .has_value());
    Check(log == std::vector<std::string>({"alpha", "beta"}));
}

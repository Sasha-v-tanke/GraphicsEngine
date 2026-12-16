#include <cstddef>
#include <cstdlib>
#include <expected>
#include <optional>
#include <stdexcept>
#include <string>
#include <typeinfo>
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
    processor.Description.InputCppType = typeid(int);
    processor.Description.OutputCppType = typeid(int);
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

    bool invoked = false;
    ImporterRegistry typed;
    NAssetPipeline::Processor typedStage = MakeStage("typed", "source", "typed", {}, log);
    typedStage.Run = [&invoked](const IrArtifact&, const NAssetPipeline::ProcessorSettings&) {
        invoked = true;
        return std::expected<IrArtifact, std::string>{IrArtifact::Create(Type("typed"), 2, sizeof(int))};
    };
    Check(typed.RegisterProcessor(std::move(typedStage)).has_value());
    const IrArtifact wrongPayload = IrArtifact::Create(Type("source"), std::string("x"), 1);
    const std::expected<IrArtifact, NAssetPipeline::ProcessorDiagnostic> wrongInput =
            typed.ExecuteProcessors(wrongPayload, std::vector<ProcessorRequest>{Request("typed")});
    Check(!wrongInput && wrongInput.error().Code == EProcessorError::PAYLOAD_TYPE_MISMATCH);
    Check(wrongInput.error().Stage == "typed" && !invoked);
    const IrArtifact invalidMetadata =
            IrArtifact::Create({"source", std::string(NAssetPipeline::MAX_SCHEMA_NAME_BYTES + 1, 'x'), 1},
                               1,
                               sizeof(int));
    ProcessorRequest invalidVersion = Request("typed");
    invalidVersion.Version = 2;
    Check(typed.ExecuteProcessors(invalidMetadata, std::vector<ProcessorRequest>{invalidVersion}).error().Code ==
          EProcessorError::VERSION_MISMATCH);
    const std::expected<IrArtifact, NAssetPipeline::ProcessorDiagnostic> rejectedMetadata =
            typed.ExecuteProcessors(invalidMetadata, std::vector<ProcessorRequest>{Request("typed")});
    Check(!rejectedMetadata && rejectedMetadata.error().Code == EProcessorError::LIMIT_EXCEEDED);
    Check(rejectedMetadata.error().Stage == "typed" && !invoked);
    Check(invalidMetadata.View<int>() != nullptr && *invalidMetadata.View<int>() == 1);

    ImporterRegistry wrongPayloadOutput;
    NAssetPipeline::Processor wrongPayloadStage = MakeStage("typed", "source", "typed", {}, log);
    wrongPayloadStage.Run = [](const IrArtifact&, const NAssetPipeline::ProcessorSettings&) {
        return std::expected<IrArtifact, std::string>{IrArtifact::Create(Type("typed"), std::string("x"), 1)};
    };
    Check(wrongPayloadOutput.RegisterProcessor(std::move(wrongPayloadStage)).has_value());
    const std::expected<IrArtifact, NAssetPipeline::ProcessorDiagnostic> wrongOutputPayload =
            wrongPayloadOutput.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("typed")});
    Check(!wrongOutputPayload && wrongOutputPayload.error().Code == EProcessorError::PAYLOAD_TYPE_MISMATCH);

    ImporterRegistry limits;
    NAssetPipeline::Processor longName = MakeStage("x", "source", "x", {}, log);
    longName.Description.Name = std::string(NAssetPipeline::MAX_STAGE_NAME_BYTES + 1, 'x');
    Check(limits.RegisterProcessor(std::move(longName)).error().Code == EProcessorError::INVALID_REGISTRATION);
    NAssetPipeline::Processor longSchema = MakeStage("x", "source", "x", {}, log);
    longSchema.Description.Input.Schema = std::string(NAssetPipeline::MAX_SCHEMA_NAME_BYTES + 1, 'x');
    Check(limits.RegisterProcessor(std::move(longSchema)).error().Code == EProcessorError::INVALID_REGISTRATION);
    NAssetPipeline::Processor longDependency = MakeStage("x", "source", "x", {}, log);
    longDependency.Description.Dependencies = {std::string(NAssetPipeline::MAX_STAGE_NAME_BYTES + 1, 'x')};
    Check(limits.RegisterProcessor(std::move(longDependency)).error().Code == EProcessorError::INVALID_REGISTRATION);
    NAssetPipeline::Processor manyDependencies = MakeStage("x", "source", "x", {}, log);
    manyDependencies.Description.Dependencies.resize(NAssetPipeline::MAX_DEPENDENCIES + 1, "dependency");
    Check(limits.RegisterProcessor(std::move(manyDependencies)).error().Code == EProcessorError::INVALID_REGISTRATION);
    NAssetPipeline::Processor missingCppType = MakeStage("x", "source", "x", {}, log);
    missingCppType.Description.InputCppType = typeid(void);
    Check(limits.RegisterProcessor(std::move(missingCppType)).error().Code == EProcessorError::INVALID_REGISTRATION);
    Check(limits.ExecuteProcessors(source,
                                   std::vector<ProcessorRequest>{
                                           Request(std::string(NAssetPipeline::MAX_STAGE_NAME_BYTES + 1, 'x'))})
                  .error()
                  .Code == EProcessorError::LIMIT_EXCEEDED);
    ProcessorRequest longRequestSchema = Request("typed");
    longRequestSchema.Settings.Schema = std::string(NAssetPipeline::MAX_SCHEMA_NAME_BYTES + 1, 'x');
    Check(typed.ExecuteProcessors(source, std::vector<ProcessorRequest>{longRequestSchema}).error().Code ==
          EProcessorError::LIMIT_EXCEEDED);
    ProcessorRequest largeSettings = Request("typed");
    largeSettings.Settings.Bytes.resize(NAssetPipeline::MAX_SETTINGS_BYTES + 1);
    Check(typed.ExecuteProcessors(source, std::vector<ProcessorRequest>{largeSettings}).error().Code ==
          EProcessorError::LIMIT_EXCEEDED);
    Check(typed.ExecuteProcessors(
                       IrArtifact::Create({std::string(NAssetPipeline::MAX_STAGE_NAME_BYTES + 1, 'x'), "fixture", 1},
                                          1,
                                          sizeof(int)),
                       std::vector<ProcessorRequest>{Request("typed")})
                  .error()
                  .Code == EProcessorError::LIMIT_EXCEEDED);
    Check(typed.ExecuteProcessors(IrArtifact::Create(Type("source"), 1, NAssetPipeline::MAX_IR_BYTES + 1),
                                  std::vector<ProcessorRequest>{Request("typed")})
                  .error()
                  .Code == EProcessorError::LIMIT_EXCEEDED);

    NAssetPipeline::Processor duplicate = MakeStage("typed", "source", "typed", {}, log);
    Check(typed.RegisterProcessor(std::move(duplicate)).error().Code == EProcessorError::INVALID_REGISTRATION);
    Check(typed.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("typed"), Request("typed")})
                  .error()
                  .Code == EProcessorError::MISSING_STAGE);
    ImporterRegistry cycle;
    Check(cycle.RegisterProcessor(MakeStage("a", "source", "a", {"b"}, log)).has_value());
    Check(cycle.RegisterProcessor(MakeStage("b", "a", "b", {"a"}, log)).has_value());
    log.clear();
    Check(cycle.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("a"), Request("b")}).error().Code ==
          EProcessorError::CYCLIC_DEPENDENCY);
    Check(log.empty());

    ImporterRegistry lateFailure;
    Check(lateFailure.RegisterProcessor(MakeStage("first", "source", "first", {}, log)).has_value());
    NAssetPipeline::Processor lateStage = MakeStage("second", "first", "second", {"first"}, log);
    lateStage.Run = [&log](const IrArtifact&, const NAssetPipeline::ProcessorSettings&) {
        log.emplace_back("second");
        return std::expected<IrArtifact, std::string>{std::unexpected("failed")};
    };
    Check(lateFailure.RegisterProcessor(std::move(lateStage)).has_value());
    log.clear();
    const std::expected<IrArtifact, NAssetPipeline::ProcessorDiagnostic> failedLate =
            lateFailure.ExecuteProcessors(source, std::vector<ProcessorRequest>{Request("second"), Request("first")});
    Check(!failedLate && failedLate.error().Stage == "second" &&
          failedLate.error().Code == EProcessorError::CALLBACK_FAILED);
    Check(log == std::vector<std::string>({"first", "second"}) && *source.View<int>() == 1);

    std::vector<int> original{1, 2};
    IrArtifact owned = IrArtifact::Create(Type("source"), original, original.size() * sizeof(int));
    original[0] = 9;
    IrArtifact shared = owned;
    owned = {};
    std::optional<std::vector<int>> editedPayload = shared.CopyForEdit<std::vector<int>>();
    Check(editedPayload.has_value());
    (*editedPayload)[1] = 9;
    Check(*shared.View<std::vector<int>>() == std::vector<int>({1, 2}));
}

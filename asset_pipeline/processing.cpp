#include "importer.h"
#include "processing.h"

#include <algorithm>
#include <expected>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

namespace NAssetPipeline {
namespace {

bool IsValidType(const IrType& type) {
    return !type.Name.empty() && type.Name.size() <= MAX_STAGE_NAME_BYTES && !type.Schema.empty() &&
           type.Schema.size() <= MAX_SCHEMA_NAME_BYTES && type.Version != 0;
}

std::expected<void, ProcessorDiagnostic> ValidateArtifact(const IrArtifact& artifact,
                                                          const IrType& expected,
                                                          std::type_index expectedCppType,
                                                          const std::string& stage) {
    if (!artifact.IsValid() || artifact.GetSizeBytes() == 0) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::EMPTY_ARTIFACT, stage, "empty artifact"});
    }
    if (artifact.GetSizeBytes() > MAX_IR_BYTES) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::LIMIT_EXCEEDED, stage, "artifact too large"});
    }
    if (!IsValidType(artifact.GetType())) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::LIMIT_EXCEEDED, stage, "invalid IR metadata"});
    }
    if (artifact.GetType().Name != expected.Name) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::TYPE_MISMATCH, stage, "IR type mismatch"});
    }
    if (artifact.GetType().Schema != expected.Schema) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::SCHEMA_MISMATCH, stage, "IR schema mismatch"});
    }
    if (artifact.GetType().Version != expected.Version) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::VERSION_MISMATCH, stage, "IR version mismatch"});
    }
    if (artifact.GetCppType() != expectedCppType) {
        return std::unexpected(
                ProcessorDiagnostic{EProcessorError::PAYLOAD_TYPE_MISMATCH, stage, "C++ payload type mismatch"});
    }
    return {};
}

} // namespace

std::expected<void, ProcessorDiagnostic> ImporterRegistry::RegisterProcessor(Processor processor) {
    const ProcessorDescription& description = processor.Description;
    if (m_processors.size() >= MAX_PROCESSORS || description.Name.empty() ||
        description.Name.size() > MAX_STAGE_NAME_BYTES || description.Version == 0 || !IsValidType(description.Input) ||
        !IsValidType(description.Output) || description.SettingsSchema.empty() ||
        description.SettingsSchema.size() > MAX_SCHEMA_NAME_BYTES || description.SettingsVersion == 0 ||
        description.InputCppType == typeid(void) || description.OutputCppType == typeid(void) || !processor.Run ||
        description.Dependencies.size() > MAX_DEPENDENCIES) {
        return std::unexpected(
                ProcessorDiagnostic{EProcessorError::INVALID_REGISTRATION, {}, "invalid processor description"});
    }
    std::set<std::string> dependencies;
    for (const std::string& dependency: description.Dependencies) {
        if (dependency.empty() || dependency.size() > MAX_STAGE_NAME_BYTES || dependency == description.Name ||
            !dependencies.insert(dependency).second) {
            return std::unexpected(
                    ProcessorDiagnostic{EProcessorError::INVALID_REGISTRATION, description.Name, "invalid dependency"});
        }
    }
    for (const Processor& registered: m_processors) {
        if (registered.Description.Name == description.Name) {
            return std::unexpected(ProcessorDiagnostic{EProcessorError::INVALID_REGISTRATION,
                                                       description.Name,
                                                       "duplicate processor name"});
        }
    }
    m_processors.push_back(std::move(processor));
    return {};
}

std::expected<IrArtifact, ProcessorDiagnostic>
ImporterRegistry::ExecuteProcessors(const IrArtifact& source, std::span<const ProcessorRequest> requests) const {
    if (requests.empty() || requests.size() > MAX_PROCESSORS) {
        return std::unexpected(ProcessorDiagnostic{EProcessorError::LIMIT_EXCEEDED, {}, "invalid stage count"});
    }
    std::map<std::string, const Processor*> selected;
    std::map<std::string, const ProcessorRequest*> settings;
    for (const ProcessorRequest& request: requests) {
        if (request.Name.empty() || request.Name.size() > MAX_STAGE_NAME_BYTES ||
            request.Settings.Schema.size() > MAX_SCHEMA_NAME_BYTES) {
            return std::unexpected(
                    ProcessorDiagnostic{EProcessorError::LIMIT_EXCEEDED, {}, "request metadata invalid"});
        }
        const auto found = std::find_if(m_processors.begin(), m_processors.end(), [&](const Processor& processor) {
            return processor.Description.Name == request.Name;
        });
        if (found == m_processors.end() || !selected.emplace(request.Name, &*found).second) {
            return std::unexpected(
                    ProcessorDiagnostic{EProcessorError::MISSING_STAGE, request.Name, "missing or repeated stage"});
        }
        if (request.Version != found->Description.Version) {
            return std::unexpected(
                    ProcessorDiagnostic{EProcessorError::VERSION_MISMATCH, request.Name, "processor version mismatch"});
        }
        if (request.Settings.Schema != found->Description.SettingsSchema ||
            request.Settings.Version != found->Description.SettingsVersion) {
            return std::unexpected(
                    ProcessorDiagnostic{EProcessorError::INVALID_SETTINGS, request.Name, "settings contract mismatch"});
        }
        if (request.Settings.Bytes.size() > MAX_SETTINGS_BYTES) {
            return std::unexpected(
                    ProcessorDiagnostic{EProcessorError::LIMIT_EXCEEDED, request.Name, "settings too large"});
        }
        settings.emplace(request.Name, &request);
    }

    std::set<std::string> completed;
    std::vector<std::string> order;
    order.reserve(selected.size());
    while (order.size() < selected.size()) {
        bool advanced = false;
        for (const auto& [name, processor]: selected) {
            if (completed.contains(name)) {
                continue;
            }
            for (const std::string& dependency: processor->Description.Dependencies) {
                if (!selected.contains(dependency)) {
                    return std::unexpected(ProcessorDiagnostic{EProcessorError::MISSING_DEPENDENCY, name, dependency});
                }
            }
            const bool ready =
                    std::ranges::all_of(processor->Description.Dependencies,
                                        [&](const std::string& dependency) { return completed.contains(dependency); });
            if (ready) {
                completed.insert(name);
                order.push_back(name);
                advanced = true;
                break;
            }
        }
        if (!advanced) {
            return std::unexpected(ProcessorDiagnostic{EProcessorError::CYCLIC_DEPENDENCY, {}, "processor cycle"});
        }
    }

    const IrArtifact* current = &source;
    IrArtifact produced;
    for (const std::string& name: order) {
        const Processor& processor = *selected.at(name);
        const std::expected<void, ProcessorDiagnostic> input =
                ValidateArtifact(*current, processor.Description.Input, processor.Description.InputCppType, name);
        if (!input) {
            return std::unexpected(input.error());
        }
        try {
            std::expected<IrArtifact, std::string> result = processor.Run(*current, settings.at(name)->Settings);
            if (!result) {
                return std::unexpected(ProcessorDiagnostic{EProcessorError::CALLBACK_FAILED,
                                                           name,
                                                           result.error().substr(0, MAX_DIAGNOSTIC_BYTES)});
            }
            const std::expected<void, ProcessorDiagnostic> output =
                    ValidateArtifact(*result, processor.Description.Output, processor.Description.OutputCppType, name);
            if (!output) {
                return std::unexpected(output.error());
            }
            produced = std::move(*result);
            current = &produced;
        } catch (...) {
            return std::unexpected(ProcessorDiagnostic{EProcessorError::CALLBACK_THREW, name, "processor threw"});
        }
    }
    return produced;
}

} // namespace NAssetPipeline

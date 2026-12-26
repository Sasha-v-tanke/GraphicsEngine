#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace graphics_engine::performance_hub {

enum class ErrorCode {
    invalid_argument,
    not_found,
    conflict,
    io,
    database,
    migration,
    artifact_missing,
    artifact_corrupt
};
struct Error {
    ErrorCode code;
    std::string message;
};
template<typename T>
using Result = std::expected<T, Error>;

enum class RunStatus {
    staged,
    completed,
    failed,
    interrupted,
    cancelled
};
struct RunTag {
    std::string key;
    std::string value;
};
struct RunDraft {
    std::string source;
    std::string job_id;
    std::string git_revision;
    std::string environment_fingerprint;
    std::string build_fingerprint;
    std::string run_config_json;
    std::optional<std::string> started_at_utc;
    std::optional<std::string> created_at_utc;
    std::optional<std::string> git_branch;
    std::optional<bool> git_dirty;
    std::optional<std::string> tags_json;
    std::optional<std::string> build_profile;
    std::optional<std::string> preset_id;
    std::optional<int> preset_revision;
    std::optional<std::string> machine_name;
    std::optional<std::string> os;
    std::optional<std::string> architecture;
    std::optional<std::string> compiler;
    std::optional<std::string> cpu;
    std::optional<std::string> gpu;
    std::vector<RunTag> tags;
};
struct Run {
    std::string id;
    RunStatus status;
    std::string source;
    std::string started_at_utc;
    std::optional<std::string> ended_at_utc;
    std::string run_config_json;
    std::string job_id;
    std::string git_revision;
    std::string environment_fingerprint;
    std::string build_fingerprint;
    std::optional<std::string> failure_reason;
};
struct ArtifactInput {
    std::filesystem::path source_file;
    std::filesystem::path relative_path;
    std::string type;
};
struct Artifact {
    std::string content_hash;
    std::uintmax_t size;
    std::string type;
    std::filesystem::path relative_path;
};
struct CaseInput {
    std::string Key;
    std::string Outcome;
};
struct MetricDescriptorInput {
    std::string Id;
    std::string GroupPath;
    std::string Unit;
    std::string Optimization;
    std::string AllowedAggregates;
};
struct MetricSampleInput {
    std::string CaseKey;
    std::string MetricId;
    int Repetition;
    double Value;
};
struct MetricAggregateInput {
    std::string CaseKey;
    std::string MetricId;
    std::string Name;
    double Value;
};
struct MeasurementsInput {
    std::vector<CaseInput> Cases;
    std::vector<MetricDescriptorInput> Descriptors;
    std::vector<MetricSampleInput> Samples;
    std::vector<MetricAggregateInput> Aggregates;
};
struct RunPage {
    std::vector<Run> runs;
    std::optional<std::string> next_cursor;
};

class Storage final {
public:
    static Result<Storage> Open(const std::filesystem::path& root);
    Storage(Storage&&) noexcept;
    Storage& operator=(Storage&&) noexcept;
    ~Storage();
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    Result<Run> CreateStage(const RunDraft& draft);
    Result<void> Complete(const std::string& run_id, const std::vector<ArtifactInput>& artifacts);
    // Completes a staged run; artifacts, measurement rows and completed status become readable together.
    // Reuses a metric ID only if its existing descriptor matches.
    Result<void> CompleteImport(const std::string& runId,
                                const std::vector<ArtifactInput>& artifacts,
                                const MeasurementsInput& measurements);
    Result<void> Fail(const std::string& run_id, std::string_view reason);
    Result<Run> EnsureJobRun(const RunDraft& draft, std::string_view job_id, std::string_view run_id);
    Result<void>
    ReconcileJobRunLink(std::string_view job_id, std::string_view run_id, std::string_view immutable_snapshot);
    Result<void> FinalizeJobRun(std::string_view run_id, RunStatus status, std::string_view reason = {});

    // Completed runs are returned only after all recorded files pass size/hash verification.
    Result<Run> Read(std::string_view run_id) const;
    // Metadata-only pagination; use Read for artifact integrity verification.
    Result<RunPage> List(std::size_t limit, std::optional<std::string_view> after_id = std::nullopt) const;
    [[nodiscard]] const std::filesystem::path& root() const noexcept;

private:
    struct Impl;
    explicit Storage(Impl* impl) noexcept;
    Impl* impl_ = nullptr;
};

} // namespace graphics_engine::performance_hub

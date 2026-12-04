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
    failed
};
struct RunDraft {
    std::string source;
    std::string job_id;
    std::string git_revision;
    std::string environment_fingerprint;
    std::string build_fingerprint;
    std::string run_config_json;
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
    std::string key;
    std::string outcome;
};
struct MetricDescriptorInput {
    std::string id;
    std::string group_path;
    std::string unit;
    std::string optimization;
    std::string allowed_aggregates;
};
struct MetricSampleInput {
    std::string case_key;
    std::string metric_id;
    int repetition;
    double value;
};
struct MetricAggregateInput {
    std::string case_key;
    std::string metric_id;
    std::string name;
    double value;
};
struct MeasurementsInput {
    std::vector<CaseInput> cases;
    std::vector<MetricDescriptorInput> descriptors;
    std::vector<MetricSampleInput> samples;
    std::vector<MetricAggregateInput> aggregates;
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
    Result<void> CompleteImport(const std::string& run_id,
                                const std::vector<ArtifactInput>& artifacts,
                                const MeasurementsInput& measurements);
    Result<void> Fail(const std::string& run_id, std::string_view reason);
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

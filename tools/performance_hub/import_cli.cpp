#include "tools/performance_hub/storage.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace ph = graphics_engine::performance_hub;

namespace {
void CrashAfterTestPoint(const std::string_view point) {
#if defined(GRAPHICS_ENGINE_PERFORMANCE_HUB_TESTING)
    const char* configured = std::getenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER");
    if (configured != nullptr && point == configured)
        std::_Exit(86);
#else
    static_cast<void>(point);
#endif
}

bool Read(std::string& value) {
    return static_cast<bool>(std::getline(std::cin, value, '\0'));
}

bool Count(std::size_t& count) {
    std::string value;
    if (!Read(value) || value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        return false;
    try {
        const auto parsed = std::stoull(value);
        if (parsed > 100000U)
            return false;
        count = static_cast<std::size_t>(parsed);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool Integer(int& number) {
    std::string value;
    if (!Read(value) || value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        return false;
    try {
        const auto parsed = std::stoll(value);
        if (parsed > std::numeric_limits<int>::max())
            return false;
        number = static_cast<int>(parsed);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool Number(double& number) {
    std::string value;
    if (!Read(value))
        return false;
    try {
        std::size_t consumed = 0;
        number = std::stod(value, &consumed);
        return consumed == value.size() && std::isfinite(number);
    } catch (const std::exception&) {
        return false;
    }
}

bool Parse(ph::RunDraft& draft, ph::MeasurementsInput& measurements) {
    std::string protocol_version;
    if (!Read(protocol_version) || protocol_version != "2" || !Read(draft.run_config_json) || !Read(draft.job_id) ||
        !Read(draft.git_revision) || !Read(draft.environment_fingerprint) || !Read(draft.build_fingerprint))
        return false;
    draft.source = "import";
    std::string git_branch;
    std::string git_dirty;
    std::string build_profile;
    std::string preset_id;
    std::string preset_revision;
    std::string machine_name;
    std::string os;
    std::string architecture;
    std::string compiler;
    std::string cpu;
    std::string gpu;
    std::string tags_json;
    if (!Read(git_branch) || !Read(git_dirty) || !Read(build_profile) || !Read(preset_id) || !Read(preset_revision) ||
        !Read(machine_name) || !Read(os) || !Read(architecture) || !Read(compiler) || !Read(cpu) || !Read(gpu) ||
        !Read(tags_json))
        return false;
    if (!git_branch.empty())
        draft.git_branch = std::move(git_branch);
    if (git_dirty == "0")
        draft.git_dirty = false;
    else if (git_dirty == "1")
        draft.git_dirty = true;
    else if (!git_dirty.empty())
        return false;
    if (!build_profile.empty())
        draft.build_profile = std::move(build_profile);
    if (!preset_id.empty())
        draft.preset_id = std::move(preset_id);
    if (!preset_revision.empty()) {
        try {
            std::size_t consumed = 0;
            const auto parsed = std::stoll(preset_revision, &consumed);
            if (consumed != preset_revision.size() || parsed <= 0 || parsed > std::numeric_limits<int>::max())
                return false;
            draft.preset_revision = static_cast<int>(parsed);
        } catch (const std::exception&) {
            return false;
        }
    }
    if (!machine_name.empty())
        draft.machine_name = std::move(machine_name);
    if (!os.empty())
        draft.os = std::move(os);
    if (!architecture.empty())
        draft.architecture = std::move(architecture);
    if (!compiler.empty())
        draft.compiler = std::move(compiler);
    if (!cpu.empty())
        draft.cpu = std::move(cpu);
    if (!gpu.empty())
        draft.gpu = std::move(gpu);
    if (!tags_json.empty())
        draft.tags_json = std::move(tags_json);
    std::size_t count = 0;
    if (!Count(count))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        ph::RunTag tag;
        if (!Read(tag.key) || !Read(tag.value))
            return false;
        draft.tags.push_back(std::move(tag));
    }
    if (!Count(count))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        ph::CaseInput item;
        if (!Read(item.Key) || !Read(item.Outcome))
            return false;
        measurements.Cases.push_back(std::move(item));
    }
    if (!Count(count))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        ph::MetricDescriptorInput item;
        if (!Read(item.Id) || !Read(item.GroupPath) || !Read(item.Unit) || !Read(item.Optimization) ||
            !Read(item.AllowedAggregates))
            return false;
        measurements.Descriptors.push_back(std::move(item));
    }
    if (!Count(count))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        ph::MetricSampleInput item;
        if (!Read(item.CaseKey) || !Read(item.MetricId) || !Integer(item.Repetition) || !Number(item.Value))
            return false;
        measurements.Samples.push_back(std::move(item));
    }
    if (!Count(count))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        ph::MetricAggregateInput item;
        if (!Read(item.CaseKey) || !Read(item.MetricId) || !Read(item.Name) || !Number(item.Value))
            return false;
        measurements.Aggregates.push_back(std::move(item));
    }
    return std::cin.peek() == std::char_traits<char>::eof();
}
} // namespace

int main(int argc, char** argv) {
    const bool terminal = argc == 9 && std::string_view(argv[1]) == "--terminal-v2";
    const bool reconcile = argc == 5 && std::string_view(argv[1]) == "--reconcile-v2";
    const bool open_storage = argc == 3 && std::string_view(argv[1]) == "--open-v2";
    if (open_storage) {
        auto storage = ph::Storage::Open(std::filesystem::path(argv[2]));
        if (!storage) {
            std::cerr << storage.error().message << '\n';
            return 1;
        }
        return 0;
    }
    const bool finalize_existing = argc == 7 && std::string_view(argv[1]) == "--finalize-existing-v2";
    if (finalize_existing) {
        std::string protocol_version;
        std::string immutable_snapshot;
        if (!Read(protocol_version) || protocol_version != "2" || !Read(immutable_snapshot) ||
            std::cin.peek() != std::char_traits<char>::eof())
            return 2;
        auto storage = ph::Storage::Open(std::filesystem::path(argv[2]));
        if (!storage) {
            std::cerr << storage.error().message << '\n';
            return 1;
        }
        auto run = storage->Read(argv[4]);
        if (!run || run->job_id != argv[3] || run->run_config_json != immutable_snapshot) {
            std::cerr << "reserved Run does not match JobId\n";
            return 1;
        }
        ph::RunStatus status = ph::RunStatus::failed;
        const std::string_view requested = argv[5];
        if (requested == "interrupted")
            status = ph::RunStatus::interrupted;
        else if (requested == "cancelled")
            status = ph::RunStatus::cancelled;
        else if (requested != "failed") {
            std::cerr << "invalid terminal status\n";
            return 2;
        }
        if (auto result = storage->FinalizeJobRun(run->id, status, argv[6]); !result) {
            std::cerr << result.error().message << '\n';
            return 1;
        }
        CrashAfterTestPoint("after-terminal-commit");
        auto finalized = storage->Read(run->id);
        if (!finalized) {
            std::cerr << finalized.error().message << '\n';
            return 1;
        }
        const auto status_name = [](const ph::RunStatus value) -> std::string_view {
            switch (value) {
            case ph::RunStatus::staged:
                return "staged";
            case ph::RunStatus::completed:
                return "completed";
            case ph::RunStatus::failed:
                return "failed";
            case ph::RunStatus::interrupted:
                return "interrupted";
            case ph::RunStatus::cancelled:
                return "cancelled";
            }
            return "unknown";
        };
        std::cout << finalized->id << '\n'
                  << status_name(finalized->status) << '\n'
                  << finalized->failure_reason.value_or("") << '\n';
        return 0;
    }
    if (reconcile) {
        std::string protocol_version;
        std::string snapshot;
        if (!Read(protocol_version) || protocol_version != "2" || !Read(snapshot) ||
            std::cin.peek() != std::char_traits<char>::eof())
            return 2;
        auto storage = ph::Storage::Open(std::filesystem::path(argv[2]));
        if (!storage) {
            std::cerr << storage.error().message << '\n';
            return 1;
        }
        if (auto result = storage->ReconcileJobRunLink(argv[3], argv[4], snapshot); !result) {
            std::cerr << result.error().message << '\n';
            return 1;
        }
        return 0;
    }
    if (!terminal && argc != 3 && argc != 6)
        return 2;

    ph::RunDraft draft;
    ph::MeasurementsInput measurements;
    if (!Parse(draft, measurements)) {
        std::cerr << "invalid import payload\n";
        return 2;
    }
    const auto root = terminal ? std::filesystem::path(argv[2]) : std::filesystem::path(argv[1]);
    auto storage = ph::Storage::Open(root);
    if (!storage) {
        std::cerr << storage.error().message << '\n';
        return 1;
    }

    ph::Result<ph::Run> run = std::unexpected(ph::Error{ph::ErrorCode::invalid_argument, "invalid import identity"});
    if (terminal) {
        draft.source = "runner";
        draft.created_at_utc = std::string(argv[6]);
        if (std::string_view(argv[7]).empty())
            draft.started_at_utc = std::nullopt;
        else
            draft.started_at_utc = std::string(argv[7]);
        run = storage->EnsureJobRun(draft, argv[3], argv[4]);
        if (!run) {
            std::cerr << run.error().message << '\n';
            return 1;
        }
        CrashAfterTestPoint("after-ensure");
        ph::RunStatus status = ph::RunStatus::failed;
        const std::string_view requested = argv[5];
        if (requested == "interrupted")
            status = ph::RunStatus::interrupted;
        else if (requested == "cancelled")
            status = ph::RunStatus::cancelled;
        else if (requested != "failed") {
            std::cerr << "invalid terminal status\n";
            return 2;
        }
        if (run->status == ph::RunStatus::staged) {
            if (auto result = storage->FinalizeJobRun(run->id, status, argv[8]); !result) {
                std::cerr << result.error().message << '\n';
                return 1;
            }
            CrashAfterTestPoint("after-terminal-commit");
            run = storage->Read(run->id);
            if (!run) {
                std::cerr << run.error().message << '\n';
                return 1;
            }
        }
        const auto status_name = [](const ph::RunStatus value) -> std::string_view {
            switch (value) {
            case ph::RunStatus::staged:
                return "staged";
            case ph::RunStatus::completed:
                return "completed";
            case ph::RunStatus::failed:
                return "failed";
            case ph::RunStatus::interrupted:
                return "interrupted";
            case ph::RunStatus::cancelled:
                return "cancelled";
            }
            return "unknown";
        };
        std::cout << run->id << '\n' << status_name(run->status) << '\n' << run->failure_reason.value_or("") << '\n';
        return 0;
    }

    if (argc == 6) {
        draft.created_at_utc = std::string(argv[4]);
        if (std::string_view(argv[5]).empty())
            draft.started_at_utc = std::nullopt;
        else
            draft.started_at_utc = std::string(argv[5]);
        run = storage->EnsureJobRun(draft, draft.job_id, argv[3]);
    } else {
        run = storage->CreateStage(draft);
    }
    if (!run) {
        std::cerr << run.error().message << '\n';
        return 1;
    }
    const std::vector<ph::ArtifactInput> artifacts{{.source_file = std::filesystem::path(argv[2]),
                                                    .relative_path = "reports/google-benchmark.json",
                                                    .type = "benchmark-json"}};
    if (auto result = storage->CompleteImport(run->id, artifacts, measurements); !result) {
        storage->Fail(run->id, result.error().message);
        std::cerr << result.error().message << '\n';
        return 1;
    }
    std::cout << run->id << '\n';
}

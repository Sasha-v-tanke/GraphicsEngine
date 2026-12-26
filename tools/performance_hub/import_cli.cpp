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
    if (!Read(draft.run_config_json) || !Read(draft.job_id) || !Read(draft.git_revision) ||
        !Read(draft.environment_fingerprint) || !Read(draft.build_fingerprint))
        return false;
    draft.source = "import";
    std::size_t count = 0;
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
    if (argc != 3 && argc != 6)
        return 2;
    ph::RunDraft draft;
    ph::MeasurementsInput measurements;
    if (!Parse(draft, measurements)) {
        std::cerr << "invalid import payload\n";
        return 2;
    }
    auto storage = ph::Storage::Open(std::filesystem::path(argv[1]));
    if (!storage) {
        std::cerr << storage.error().message << '\n';
        return 1;
    }
    ph::Result<ph::Run> run = std::unexpected(ph::Error{ph::ErrorCode::invalid_argument, "invalid import identity"});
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

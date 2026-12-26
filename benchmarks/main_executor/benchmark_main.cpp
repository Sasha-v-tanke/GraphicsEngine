#include <benchmark/benchmark.h>

#include <string>
#include <vector>

#include <dyld_observer.h>

namespace {

bool ReadOption(int& index, int& argc, char** argv, const char* prefix, std::string& value) {
    const std::string argument = argv[index];
    const std::string option = prefix;
    if (!argument.starts_with(option)) {
        return false;
    }
    value = argument.substr(option.size());
    for (int position = index; position + 1 < argc; ++position) {
        argv[position] = argv[position + 1];
    }
    --argc;
    argv[argc] = nullptr;
    --index;
    return true;
}

bool ValidateSingleCaseInvocation(int argc, char** argv,
                                 const NBenchmarks::NDyldObserver::SRequest& request) {
    const std::string expectedFilter = "--benchmark_filter=^" + request.BenchmarkCase + "$";
    uint32_t filterCount = 0;
    uint32_t repetitionCount = 0;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument.starts_with("--benchmark_filter=")) {
            if (argument != expectedFilter) {
                return false;
            }
            ++filterCount;
        } else if (argument.starts_with("--benchmark_repetitions=")) {
            if (argument != "--benchmark_repetitions=1") {
                return false;
            }
            ++repetitionCount;
        }
    }
    return filterCount == 1 && repetitionCount == 1;
}

bool ParseObserverOptions(int& argc, char** argv, NBenchmarks::NDyldObserver::SRequest& request,
                          bool& requested) {
    using namespace NBenchmarks::NDyldObserver;
    requested = false;
    bool repetitionProvided = false;
    for (int index = 1; index < argc; ++index) {
        requested = ReadOption(index, argc, argv, "--ge-observer-sidecar=", request.SidecarPath) || requested;
        requested = ReadOption(index, argc, argv, "--ge-observer-identity=", request.IdentityDigest) || requested;
        requested = ReadOption(index, argc, argv, "--ge-observer-measurement=", request.MeasurementId) || requested;
        requested = ReadOption(index, argc, argv, "--ge-observer-build=", request.BuildSnapshotId) || requested;
        requested = ReadOption(index, argc, argv, "--ge-observer-executable=", request.ExecutableSha256) || requested;
        requested = ReadOption(index, argc, argv, "--ge-observer-case=", request.BenchmarkCase) || requested;
        std::string repetition;
        if (ReadOption(index, argc, argv, "--ge-observer-repetition=", repetition)) {
            if (repetitionProvided) {
                return false;
            }
            repetitionProvided = true;
            try {
                std::size_t consumed = 0;
                const unsigned long value = std::stoul(repetition, &consumed, 10);
                if (consumed != repetition.size() || value > 4) {
                    return false;
                }
                request.Repetition = static_cast<uint32_t>(value);
            } catch (...) {
                return false;
            }
            requested = true;
        }
    }

    if (!requested) {
        return true;
    }

    return !request.SidecarPath.empty()
        && !request.IdentityDigest.empty()
        && !request.MeasurementId.empty()
        && !request.BuildSnapshotId.empty()
        && !request.ExecutableSha256.empty()
        && !request.BenchmarkCase.empty()
        && request.Repetition <= 4;
}

} // namespace

int main(int argc, char** argv) {
    using namespace NBenchmarks::NDyldObserver;

    SRequest request;
    bool observerRequested = false;
    if (!ParseObserverOptions(argc, argv, request, observerRequested)) {
        return UNQUALIFIED_EXIT_CODE;
    }

    static CObserver observer;
    if (observerRequested && !ValidateSingleCaseInvocation(argc, argv, request)) {
        return UNQUALIFIED_EXIT_CODE;
    }
    if (observerRequested && !observer.Start(request)) {
        observer.WriteSidecar(false, UNQUALIFIED_EXIT_CODE);
        return UNQUALIFIED_EXIT_CODE;
    }

    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
        benchmark::Shutdown();
        return 1;
    }

    if (observerRequested && !observer.ReconcileInitial()) {
        observer.WriteSidecar(false, UNQUALIFIED_EXIT_CODE);
        benchmark::Shutdown();
        return UNQUALIFIED_EXIT_CODE;
    }

    if (observerRequested && !observer.BeginInvocation()) {
        observer.WriteSidecar(false, UNQUALIFIED_EXIT_CODE);
        benchmark::Shutdown();
        return UNQUALIFIED_EXIT_CODE;
    }

    benchmark::RunSpecifiedBenchmarks();

    if (observerRequested) {
        const bool boundaryValid = observer.EndInvocation();
        const bool sidecarValid = observer.WriteSidecar(boundaryValid, 0);
        benchmark::Shutdown();
        if (!boundaryValid || !sidecarValid || !observer.IsQualified()) {
            return UNQUALIFIED_EXIT_CODE;
        }
    } else {
        benchmark::Shutdown();
    }

    return 0;
}

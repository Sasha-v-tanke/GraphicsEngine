#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

// clang-format off
#include <gtest/gtest.h>

#include <application/runtime/presentation_runtime.h>
#include <ecs/world.h>
#include <engine/controller/frame_scheduler.h>
#include <graphics/backend/backend.h>
#include <graphics/backend/completion_access.h>
#include <graphics/backend/factory.h>
#include <lib/common/error/exception.h>
#include <renderer/extraction.h>
#include <renderer/renderer.h>
#include <resources/resource_manager.h>
// clang-format on

namespace {

using NGraphics::ECompletionStatus;
using NGraphics::ESubmissionDrainStatus;
struct WorkProbe {
    using Clock = std::chrono::steady_clock;

    WorkProbe()
        : Finished(FinishedSignal.get_future()) {
    }

    static std::uint64_t RunWork(std::atomic<std::uint64_t>& progress) {
        const auto deadline = Clock::now() + std::chrono::milliseconds{40};
        std::uint64_t checksum = 1;
        do {
            for (std::size_t index = 0; index < 1024; ++index) {
                checksum = checksum * 1664525U + static_cast<std::uint64_t>(index);
            }
            progress.fetch_add(1024, std::memory_order_relaxed);
        } while (Clock::now() < deadline);
        return checksum;
    }

    void Release() noexcept {
        if (!Released.exchange(true)) {
            Go.release();
        }
    }

    void RunUpdate() {
        Ready.store(true, std::memory_order_release);
        Go.acquire();
        UpdateStart = Clock::now();
        Started.store(true, std::memory_order_release);
        UpdateChecksum = RunWork(UpdateProgress);
        UpdateEnd = Clock::now();
        FinishedSignal.set_value();
    }

    void RunBackend() {
        const auto timeout = Clock::now() + std::chrono::seconds{2};
        while (!Ready.load(std::memory_order_acquire) && Clock::now() < timeout) {
            std::this_thread::yield();
        }
        Release();
        while (!Started.load(std::memory_order_acquire) && Clock::now() < timeout) {
            std::this_thread::yield();
        }
        BackendStart = Clock::now();
        UpdateProgressAtBackendStart = UpdateProgress.load(std::memory_order_relaxed);
        BackendChecksum = RunWork(BackendProgress);
        UpdateProgressAtBackendEnd = UpdateProgress.load(std::memory_order_relaxed);
        BackendEnd = Clock::now();
    }

    std::binary_semaphore Go{0};
    std::atomic_bool Released{false};
    std::atomic_bool Ready{false};
    std::atomic_bool Started{false};
    std::atomic<std::uint64_t> UpdateProgress{0};
    std::atomic<std::uint64_t> BackendProgress{0};
    std::promise<void> FinishedSignal;
    std::future<void> Finished;
    Clock::time_point UpdateStart;
    Clock::time_point UpdateEnd;
    Clock::time_point BackendStart;
    Clock::time_point BackendEnd;
    std::uint64_t UpdateProgressAtBackendStart = 0;
    std::uint64_t UpdateProgressAtBackendEnd = 0;
    std::uint64_t UpdateChecksum = 0;
    std::uint64_t BackendChecksum = 0;
};

class ScriptedBackend final: public NGraphics::NBackend::IGraphicsBackend {
public:
    NGraphics::GraphicsCapabilities Capabilities = [] {
        NGraphics::GraphicsCapabilities capabilities{};
        capabilities.Presentation = true;
        capabilities.TimelineCompletion = true;
        capabilities.MaxFramesInFlight = 3;
        return capabilities;
    }();
    std::vector<NGraphics::FrameSubmission> Attempts;
    std::uint64_t CompletedValue = 0;
    std::uint64_t NextValue = 0;
    int NotReadyCount = 0;
    int OutOfDateCount = 0;
    bool FailBeforeSubmit = false;
    bool FailAfterSubmit = false;
    bool DeviceLost = false;
    bool Suspended = false;
    bool TwoQueues = false;
    bool FailOtherQueue = false;
    bool RejectOtherQueue = false;
    bool QueryUnavailable = false;
    mutable unsigned int UnavailableQueries = 0;
    std::uint64_t CompletedOther = 0;
    std::uint64_t QueueEpoch = 1;
    std::function<NGraphics::ESubmissionDrainStatus()> OnDrain;
    WorkProbe* ActiveWork = nullptr;
    [[nodiscard]] const NGraphics::GraphicsCapabilities& GetCapabilities() const noexcept override {
        return Capabilities;
    }
    std::uint64_t SubmitFrame(NGraphics::FrameSubmission) override {
        throw std::runtime_error{"wrong API"};
    }
    void SetPresentationSize(int width, int height) override {
        Suspended = width <= 0 || height <= 0;
    }
    NGraphics::NBackend::BackendFrameResult TrySubmitFrame(NGraphics::FrameSubmission submission) override {
        Attempts.push_back(submission);
        if (ActiveWork != nullptr) {
            ActiveWork->RunBackend();
        }
        if (FailBeforeSubmit) {
            return {.Status = NGraphics::EFrameSubmissionStatus::FAILED,
                    .Failure = std::make_exception_ptr(std::runtime_error{"record/submit failed"})};
        }
        if (Suspended) {
            return {.Status = NGraphics::EFrameSubmissionStatus::SUSPENDED};
        }
        if (NotReadyCount > 0) {
            --NotReadyCount;
            return {.Status = NGraphics::EFrameSubmissionStatus::NOT_READY};
        }
        if (OutOfDateCount > 0) {
            --OutOfDateCount;
            return {.Status = NGraphics::EFrameSubmissionStatus::OUT_OF_DATE};
        }
        return Accept(++NextValue);
    }
    [[nodiscard]] NGraphics::NBackend::BackendFrameResult Accept(std::uint64_t value) const {
        return {.Status = FailAfterSubmit ? NGraphics::EFrameSubmissionStatus::FAILED
                                          : NGraphics::EFrameSubmissionStatus::PRESENTED,
                .CompletionValue = value,
                .Failure = FailAfterSubmit ? std::make_exception_ptr(std::runtime_error{"present failed"}) : nullptr};
    }
    [[nodiscard]] bool IsCompleted(std::uint64_t value) const override {
        if (DeviceLost) {
            throw std::runtime_error{"device lost"};
        }
        return value <= CompletedValue;
    }
    NGraphics::FrameSubmissionSetResult TrySubmitFrameSet(NGraphics::FrameSubmission submission,
                                                          std::uint64_t owner) override {
        if (!TwoQueues) {
            return IGraphicsBackend::TrySubmitFrameSet(std::move(submission), owner);
        }
        const std::uint64_t value = NextValue + 1;
        const NGraphics::CompletionPoint first = NGraphics::NBackend::CompletionAccess::Make(owner, value);
        const NGraphics::CompletionPoint second =
                NGraphics::NBackend::CompletionAccess::Make(owner, value, 2, QueueEpoch);
        const std::array points{first, second, first};
        NGraphics::CompletionSet completion =
                RejectOtherQueue ? NGraphics::CompletionSet{first} : NGraphics::CompletionSet{points};
        const std::exception_ptr queueFailure =
                RejectOtherQueue ? std::make_exception_ptr(std::runtime_error{"second queue rejected submit"})
                                 : nullptr;
        const NGraphics::NBackend::BackendFrameResult result = TrySubmitFrame(std::move(submission));
        if (result.CompletionValue == 0) {
            return {.Status = result.Status, .Completion = {}, .Failure = result.Failure};
        }
        return {.Status = queueFailure ? NGraphics::EFrameSubmissionStatus::FAILED : result.Status,
                .Completion = std::move(completion),
                .Failure = queueFailure ? queueFailure : result.Failure};
    }

    [[nodiscard]] NGraphics::ECompletionStatus GetCompletionStatus(NGraphics::CompletionPoint point) const override {
        using NGraphics::ECompletionStatus;
        using NGraphics::NBackend::CompletionAccess;
        if (QueryUnavailable) {
            ++UnavailableQueries;
            throw std::runtime_error{"completion query unavailable"};
        }
        if (CompletionAccess::GetQueue(point) == 2 && CompletionAccess::GetQueueEpoch(point) != QueueEpoch) {
            throw std::invalid_argument{"stale mock queue"};
        }
        if (DeviceLost) {
            return ECompletionStatus::FAILED;
        }
        if (CompletionAccess::GetQueue(point) == 2 && TwoQueues) {
            if (point.GetValue() > CompletedOther) {
                return ECompletionStatus::PENDING;
            }
            return FailOtherQueue ? ECompletionStatus::FAILED : ECompletionStatus::SUCCEEDED;
        }
        return IGraphicsBackend::GetCompletionStatus(point);
    }

    [[nodiscard]] NGraphics::ESubmissionDrainStatus
    DrainSubmissions(const NGraphics::CompletionSet& completion) override {
        for (const NGraphics::CompletionPoint point: completion.GetPoints()) {
            if (NGraphics::NBackend::CompletionAccess::GetQueue(point) == 2 &&
                NGraphics::NBackend::CompletionAccess::GetQueueEpoch(point) != QueueEpoch) {
                throw std::invalid_argument{"stale mock queue"};
            }
        }
        return OnDrain ? OnDrain() : NGraphics::ESubmissionDrainStatus::UNCONFIRMED;
    }

    std::uint64_t CreateBuffer(const NGraphics::BufferDescriptor&) override {
        return 1;
    }
    void DestroyBuffer(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateGraphicsPipeline(const NGraphics::GraphicsPipelineDescriptor&) override {
        return 1;
    }
    void DestroyGraphicsPipeline(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateImage(const NGraphics::ImageDescriptor&) override {
        return 1;
    }
    void DestroyImage(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateImageView(const NGraphics::ImageViewDescriptor&) override {
        return 1;
    }
    void DestroyImageView(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateSampler(const NGraphics::SamplerDescriptor&) override {
        return 1;
    }
    void DestroySampler(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
};

class ScriptedGameOutput final: public NApplication::NRuntime::IGameOutput {
public:
    explicit ScriptedGameOutput(std::unique_ptr<NGraphics::Graphics> graphics)
        : m_graphics(std::move(graphics)) {
    }

    void Start() override {
    }

    void SetPresentationSize(int width, int height) override {
        m_graphics->SetPresentationSize(width, height);
    }

    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan) override {
        EXPECT_EQ(world.GetFrame(), plan.GetFrame());
        return m_graphics->TrySubmitFrameSet({.FrameIndex = plan.GetFrame().ApplicationFrameIndex,
                                              .FrameSlotIndex = plan.GetFrame().FrameSlotIndex,
                                              .ResourceUseRecords = {}});
    }

    [[nodiscard]] ECompletionStatus GetCompletionStatus(const NGraphics::CompletionSet& completion) const override {
        return m_graphics->GetCompletionStatus(completion);
    }

    [[nodiscard]] ESubmissionDrainStatus DrainSubmissions(const NGraphics::CompletionSet& completion) override {
        return NGraphics::NBackend::CompletionAccess::Drain(*m_graphics, completion);
    }

    void Stop() noexcept override {
    }

private:
    std::unique_ptr<NGraphics::Graphics> m_graphics;
};

std::unique_ptr<NApplication::NRuntime::PresentationRuntime>
MakePresentation(std::unique_ptr<NGraphics::Graphics> graphics, bool isGame) {
    if (isGame) {
        return std::make_unique<NApplication::NRuntime::PresentationRuntime>(
                std::make_unique<ScriptedGameOutput>(std::move(graphics)));
    }
    return std::make_unique<NApplication::NRuntime::PresentationRuntime>(std::move(graphics));
}

void PublishDraw(const NEngine::NRuntime::FrameContext& frame,
                 NApplication::NRuntime::PresentationRuntime& presentation,
                 bool isGame,
                 const NEcs::World& world,
                 const NResources::ResourceManager& resources) {
    if (isGame) {
        const NRenderer::RenderWorld& snapshot =
                NRenderer::NInternal::ExtractRenderWorld(world, resources, frame.GetStorage());
        const NRenderer::RenderPlan& plan = NRenderer::Renderer::Prepare(snapshot, frame.GetMemoryResource());
        presentation.Consume(frame, snapshot, plan);
    } else {
        presentation.Draw(frame);
    }
}

struct ArenaUse {
    explicit ArenaUse(std::atomic_uint& released)
        : Released(released) {
    }
    ~ArenaUse() {
        ++Released;
    }

    std::atomic_uint& Released;
};

class MatrixRuntime final: public NEngine::NRuntime::IFrameRuntime {
public:
    MatrixRuntime(std::unique_ptr<NGraphics::Graphics> graphics, bool game)
        : m_game(game)
        , m_presentation(MakePresentation(std::move(graphics), game)) {
        m_presentation->Start();
    }

    void Update(const NEngine::NRuntime::FrameContext&) override {
    }

    void Draw(const NEngine::NRuntime::FrameContext& frame) override {
        static_cast<void>(frame.GetStorage().Emplace<ArenaUse>(Released));
        PublishDraw(frame, *m_presentation, m_game, m_world, m_resources);
    }

    void Drain() noexcept override {
        m_presentation->Drain();
    }

    NApplication::NRuntime::PresentationRuntime& GetPresentation() noexcept {
        return *m_presentation;
    }

    std::atomic_uint Released{0};

private:
    bool m_game;
    std::unique_ptr<NApplication::NRuntime::PresentationRuntime> m_presentation;
    NEcs::World m_world;
    NResources::ResourceManager m_resources;
};

struct Fixture {
    ScriptedBackend* Backend = nullptr;
    std::unique_ptr<NApplication::NRuntime::PresentationRuntime> Runtime;
    NEngine::NController::FrameScheduler Scheduler;
    bool IsGame;
    NEcs::World World;
    NResources::ResourceManager Resources;

    explicit Fixture(std::size_t count = 1, bool isGame = false)
        : Scheduler({.MaxActiveFrames = count})
        , IsGame(isGame) {
        auto backend = std::make_unique<ScriptedBackend>();
        Backend = backend.get();
        // Graphics is nonmovable: direct new preserves guaranteed copy elision, unlike make_unique.
        // NOLINTNEXTLINE(modernize-make-unique)
        std::unique_ptr<NGraphics::Graphics> graphics{
                new NGraphics::Graphics{NGraphics::NBackend::CreateGraphicsForBackend(std::move(backend))}};
        Runtime = MakePresentation(std::move(graphics), IsGame);
        Runtime->Start();
    }
    NEngine::NController::FrameHandle Enqueue() {
        const auto frame = *Scheduler.TryAcquireFrame();
        Scheduler.ArmFrame(frame);
        Scheduler.BeginUpdate(frame);
        Scheduler.EndUpdate(frame);
        Scheduler.SignalDraw(frame);
        Scheduler.BeginFinalize(frame);
        PublishDraw({frame, Scheduler.GetFrameStorage(frame)}, *Runtime, IsGame, World, Resources);
        return frame;
    }
};

TEST(PresentationRuntime, RetainsFrameAndIdentityAcrossBackpressureAndSuspension) {
    Fixture fixture;
    const auto frame = fixture.Enqueue();
    const auto completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->NotReadyCount = 1;
    fixture.Backend->OutOfDateCount = 1;
    fixture.Runtime->Pump(64, 64);
    EXPECT_EQ(fixture.Backend->NotReadyCount, 0);
    EXPECT_EQ(fixture.Backend->OutOfDateCount, 1);
    EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    fixture.Runtime->Pump(64, 64);
    EXPECT_EQ(fixture.Backend->OutOfDateCount, 0);
    fixture.Runtime->Pump(0, 0);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Submitted, 0);
    EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    fixture.Runtime->Pump(64, 64);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Submitted, 1);
    EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame().has_value());
    for (const auto& submission: fixture.Backend->Attempts) {
        EXPECT_EQ(submission.FrameIndex, frame.GetFrameIndex());
        EXPECT_EQ(submission.FrameSlotIndex, frame.GetSlotIndex());
    }
    fixture.Backend->CompletedValue = 1;
    fixture.Runtime->Pump(64, 64);
    EXPECT_NO_THROW(completion.get());
    fixture.Scheduler.BeginGpu(frame);
    fixture.Scheduler.CompleteGpu(frame);
    fixture.Scheduler.RecycleFrame(frame);
    const auto reused = fixture.Enqueue();
    EXPECT_EQ(reused.GetSlotIndex(), frame.GetSlotIndex());
    EXPECT_EQ(reused.GetFrameIndex(), frame.GetFrameIndex() + 1);
    const auto nextCompletion = fixture.Scheduler.GetGpuCompletion(reused);
    EXPECT_EQ(nextCompletion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    fixture.Runtime->Pump(64, 64);
    EXPECT_EQ(fixture.Backend->Attempts.back().FrameIndex, reused.GetFrameIndex());
    EXPECT_EQ(nextCompletion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    fixture.Backend->CompletedValue = 2;
    fixture.Runtime->Pump(64, 64);
    EXPECT_NO_THROW(nextCompletion.get());
    fixture.Runtime->Drain();
}

TEST(PresentationRuntime, OutOfOrderWorkersCannotReorderSubmissions) {
    Fixture fixture{3};
    // Build frame contexts, then publish draw intents in reverse worker completion order.
    std::vector<NEngine::NController::FrameHandle> frames;
    for (int index = 0; index < 3; ++index) {
        const auto frame = *fixture.Scheduler.TryAcquireFrame();
        fixture.Scheduler.ArmFrame(frame);
        fixture.Scheduler.BeginUpdate(frame);
        fixture.Scheduler.EndUpdate(frame);
        fixture.Scheduler.SignalDraw(frame);
        fixture.Scheduler.BeginFinalize(frame);
        frames.push_back(frame);
    }
    for (std::size_t index = 3; index-- > 0;) {
        fixture.Runtime->Draw({frames[index], fixture.Scheduler.GetFrameStorage(frames[index])});
        fixture.Runtime->Pump(64, 64);
    }
    fixture.Runtime->Pump(64, 64);
    fixture.Runtime->Pump(64, 64);
    ASSERT_EQ(fixture.Backend->Attempts.size(), 3);
    for (std::size_t index = 0; index < 3; ++index) {
        EXPECT_EQ(fixture.Backend->Attempts[index].FrameIndex, index);
        EXPECT_EQ(fixture.Backend->Attempts[index].FrameSlotIndex, index);
    }
    fixture.Backend->CompletedValue = 3;
    fixture.Runtime->Drain();
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 3);
}

TEST(PresentationRuntime, PresentFailureKeepsCompletionPendingUntilGpuFinishes) {
    Fixture fixture;
    const auto frame = fixture.Enqueue();
    const auto completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->FailAfterSubmit = true;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), std::runtime_error);
    EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame().has_value());
    fixture.Backend->CompletedValue = 1;
    fixture.Runtime->Drain();
    EXPECT_THROW(completion.get(), std::runtime_error);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Submitted, 1);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 1);
}

TEST(PresentationRuntime, DeviceLossTerminatesCompletionWithFailure) {
    Fixture fixture;
    const auto frame = fixture.Enqueue();
    const auto completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Runtime->Pump(64, 64);
    fixture.Backend->DeviceLost = true;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), NCommon::Exception);
    fixture.Runtime->Drain();
    EXPECT_THROW(completion.get(), NCommon::Exception);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 0);
}

TEST(PresentationRuntime, RecordFailureDoesNotProduceSubmissionAndShutdownCancelsQueuedIntent) {
    Fixture fixture;
    const auto frame = fixture.Enqueue();
    fixture.Backend->FailBeforeSubmit = true;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), std::runtime_error);
    fixture.Runtime->Drain();
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Submitted, 0);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Abandoned, 1);
    EXPECT_THROW(fixture.Scheduler.GetGpuCompletion(frame).get(), std::runtime_error);
}

class CompletionFailures: public testing::TestWithParam<bool> {};

TEST_P(CompletionFailures, PartialPresentFailureWaitsForBothAcceptedTokensDuringDrain) {
    Fixture fixture{1, GetParam()};
    const auto frame = fixture.Enqueue();
    const std::shared_future<void> completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->TwoQueues = true;
    fixture.Backend->FailAfterSubmit = true;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), std::runtime_error);
    fixture.Backend->CompletedOther = 1;
    fixture.Runtime->Pump(64, 64);
    EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame());
    fixture.Backend->CompletedValue = 1;
    fixture.Runtime->Drain();
    fixture.Runtime->Drain();
    EXPECT_THROW(completion.get(), std::runtime_error);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 1);
}

TEST_P(CompletionFailures, PartialSubmitRetainsOnlyAcceptedTokens) {
    Fixture fixture{1, GetParam()};
    const auto frame = fixture.Enqueue();
    const std::shared_future<void> completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->TwoQueues = true;
    fixture.Backend->RejectOtherQueue = true;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), std::runtime_error);
    EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    fixture.Backend->CompletedValue = 1;
    fixture.Runtime->Pump(64, 64);
    ASSERT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::ready);
    EXPECT_THROW(completion.get(), std::runtime_error);
    fixture.Runtime->Drain();
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 1);
}

TEST_P(CompletionFailures, FailedTokenDoesNotSignalWhileAnotherQueueIsPending) {
    Fixture fixture{1, GetParam()};
    const auto frame = fixture.Enqueue();
    const std::shared_future<void> completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->TwoQueues = true;
    fixture.Backend->FailOtherQueue = true;
    fixture.Runtime->Pump(64, 64);
    fixture.Backend->CompletedOther = 1;
    fixture.Runtime->Pump(64, 64);
    EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
    EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame());
    fixture.Backend->CompletedValue = 1;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), NCommon::Exception);
    fixture.Runtime->Drain();
    EXPECT_THROW(completion.get(), NCommon::Exception);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 0);
}

TEST_P(CompletionFailures, DrainPreservesAcceptedWorkThroughUnknownErrors) {
    Fixture fixture{1, GetParam()};
    const auto frame = fixture.Enqueue();
    const std::shared_future<void> completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->TwoQueues = true;
    fixture.Runtime->Pump(64, 64);
    fixture.Backend->QueryUnavailable = true;
    EXPECT_THROW(fixture.Runtime->Pump(64, 64), std::runtime_error);

    int attempts = 0;
    fixture.Backend->OnDrain = [&] {
        EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
        EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame());
        ++attempts;
        if (attempts == 1) {
            throw std::runtime_error{"unknown drain error"};
        }
        if (attempts == 2) {
            throw std::runtime_error{"driver drain timed out"};
        }
        if (attempts == 4) {
            fixture.Backend->QueryUnavailable = false;
            fixture.Backend->CompletedOther = 1;
            fixture.Backend->CompletedValue = 1;
        }
        return ESubmissionDrainStatus::UNCONFIRMED;
    };

    fixture.Runtime->Drain();
    EXPECT_EQ(attempts, 4);
    EXPECT_THROW(completion.get(), std::runtime_error);
}

TEST_P(CompletionFailures, ConfirmedDrainSettlesUnavailableQueriesWithFailure) {
    Fixture fixture{1, GetParam()};
    const NEngine::NController::FrameHandle frame = fixture.Enqueue();
    const std::shared_future<void> completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->TwoQueues = true;
    fixture.Runtime->Pump(64, 64);
    ASSERT_EQ(fixture.Runtime->GetDiagnostics().Submitted, 1);
    fixture.Scheduler.BeginGpu(frame);
    fixture.Backend->QueryUnavailable = true;

    unsigned int drainAttempts = 0;
    unsigned int queriesAtConfirmation = 0;
    fixture.Backend->OnDrain = [&] {
        EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
        EXPECT_EQ(fixture.Scheduler.GetState(frame), NEngine::NController::EFrameState::GPU_IN_FLIGHT);
        EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame());
        if (++drainAttempts == 1) {
            return ESubmissionDrainStatus::UNCONFIRMED;
        }
        queriesAtConfirmation = fixture.Backend->UnavailableQueries;
        return ESubmissionDrainStatus::DRAINED;
    };

    fixture.Runtime->Drain();
    EXPECT_EQ(drainAttempts, 2U);
    EXPECT_EQ(fixture.Backend->UnavailableQueries, queriesAtConfirmation + 1);
    ASSERT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::ready);
    EXPECT_THROW(completion.get(), std::runtime_error);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 0);
    EXPECT_FALSE(fixture.Scheduler.TryAcquireFrame());
}

TEST_P(CompletionFailures, ConfirmedOwnerLossCanSettleAllAcceptedTokensDuringDrain) {
    Fixture fixture{1, GetParam()};
    const auto frame = fixture.Enqueue();
    const std::shared_future<void> completion = fixture.Scheduler.GetGpuCompletion(frame);
    fixture.Backend->TwoQueues = true;
    fixture.Runtime->Pump(64, 64);
    fixture.Backend->QueryUnavailable = true;
    fixture.Backend->OnDrain = [&] {
        EXPECT_EQ(completion.wait_for(std::chrono::seconds{0}), std::future_status::timeout);
        return ESubmissionDrainStatus::DEVICE_LOST;
    };
    fixture.Runtime->Drain();
    EXPECT_THROW(completion.get(), std::runtime_error);
    EXPECT_EQ(fixture.Runtime->GetDiagnostics().Completed, 0);
}

INSTANTIATE_TEST_SUITE_P(BothOutputs, CompletionFailures, testing::Bool());

TEST(PresentationRuntime, QueriesRejectStaleQueueEpochAndForeignBackend) {
    auto backend = std::make_unique<ScriptedBackend>();
    ScriptedBackend& observer = *backend;
    observer.TwoQueues = true;
    NGraphics::Graphics graphics = NGraphics::NBackend::CreateGraphicsForBackend(std::move(backend));
    const NGraphics::FrameSubmissionSetResult result = graphics.TrySubmitFrameSet({.ResourceUseRecords = {}});
    ASSERT_EQ(result.Completion.GetPoints().size(), 2);
    EXPECT_EQ(result.Completion.GetPoints()[0].GetValue(), result.Completion.GetPoints()[1].GetValue());
    observer.CompletedValue = observer.CompletedOther = 1;
    EXPECT_EQ(graphics.GetCompletionStatus(result.Completion), ECompletionStatus::SUCCEEDED);
    EXPECT_TRUE(graphics.IsCompleted(result.Completion.GetPoints().front()));
    EXPECT_THROW(static_cast<void>(graphics.IsCompleted(result.Completion.GetPoints().back())), NCommon::Exception);

    const NGraphics::Graphics other =
            NGraphics::NBackend::CreateGraphicsForBackend(std::make_unique<ScriptedBackend>());
    EXPECT_THROW(static_cast<void>(other.GetCompletionStatus(result.Completion)), NCommon::Exception);
    observer.QueueEpoch = 2;
    EXPECT_THROW(static_cast<void>(graphics.GetCompletionStatus(result.Completion)), std::invalid_argument);
}

class CompletionMatrix: public testing::TestWithParam<std::tuple<bool, std::size_t, std::size_t>> {};

TEST_P(CompletionMatrix, RecyclesArenaOnlyAfterEveryQueueCompletes) {
    const auto [isGame, workers, slots] = GetParam();
    auto backend = std::make_unique<ScriptedBackend>();
    ScriptedBackend& observer = *backend;
    observer.TwoQueues = true;
    std::unique_ptr<NGraphics::Graphics> graphics{
            new NGraphics::Graphics{NGraphics::NBackend::CreateGraphicsForBackend(std::move(backend))}};
    auto runtime = std::make_unique<MatrixRuntime>(std::move(graphics), isGame);
    MatrixRuntime& probe = *runtime;
    NApplication::NRuntime::PresentationRuntime& presentation = probe.GetPresentation();
    auto engine = NEngine::NRuntime::EngineFactory::Create({.MaxActiveFrames = slots, .WorkerCount = workers},
                                                           std::move(runtime));
    struct DrainOnExit {
        ScriptedBackend& Backend;
        ~DrainOnExit() {
            Backend.CompletedOther = Backend.CompletedValue = Backend.NextValue;
        }
    } drainOnExit{observer};

    engine->Start();
    for (std::size_t index = 0; index < slots; ++index) {
        ASSERT_TRUE(engine->Update());
        ASSERT_TRUE(engine->Draw());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (presentation.GetDiagnostics().Submitted <= index && std::chrono::steady_clock::now() < deadline) {
            presentation.Pump(64, 64);
            std::this_thread::yield();
        }
        ASSERT_EQ(presentation.GetDiagnostics().Submitted, index + 1);
    }

    observer.CompletedOther = slots;
    presentation.Pump(64, 64);
    EXPECT_EQ(presentation.GetDiagnostics().Completed, 0);
    EXPECT_FALSE(engine->TryBeginFrame());
    EXPECT_EQ(probe.Released.load(), 0U);
    EXPECT_EQ(engine->GetGpuRecycledFrameCount(), 0U);

    observer.CompletedValue = slots;
    presentation.Pump(64, 64);
    EXPECT_EQ(presentation.GetDiagnostics().Completed, slots);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    std::optional<NEngine::FrameKey> recycled;
    while (!recycled && std::chrono::steady_clock::now() < deadline) {
        recycled = engine->TryBeginFrame();
        std::this_thread::yield();
    }
    ASSERT_TRUE(recycled);
    EXPECT_EQ(recycled->GetSlotIndex(), 0U);
    EXPECT_TRUE(engine->AbortFrame(*recycled));
    engine->Stop();
    EXPECT_FALSE(engine->GetLastError());
    EXPECT_EQ(probe.Released.load(), slots);
    EXPECT_EQ(engine->GetGpuRecycledFrameCount(), slots);
}

INSTANTIATE_TEST_SUITE_P(BothOutputs,
                         CompletionMatrix,
                         testing::Combine(testing::Bool(), testing::Values(1U, 2U, 8U), testing::Values(1U, 2U, 3U)));

TEST(PresentationRuntime, BackendSubmitOverlapsNextUpdateAndPreviousGpu) {
    auto backend = std::make_unique<ScriptedBackend>();
    auto* native = backend.get();
    std::unique_ptr<NGraphics::Graphics> graphics{
            new NGraphics::Graphics{NGraphics::NBackend::CreateGraphicsForBackend(std::move(backend))}};
    auto runtime = std::make_unique<NApplication::NRuntime::PresentationRuntime>(std::move(graphics));
    auto* presentation = runtime.get();
    presentation->Start();
    auto engine =
            NEngine::NRuntime::EngineFactory::Create({.MaxActiveFrames = 3, .WorkerCount = 2}, std::move(runtime));
    struct ReleaseGuard {
        ScriptedBackend& Backend;
        std::vector<std::shared_ptr<WorkProbe>> Probes;
        ~ReleaseGuard() {
            Backend.ActiveWork = nullptr;
            for (const auto& probe: Probes) {
                probe->Release();
            }
            Backend.CompletedValue = Backend.NextValue;
        }
    } release{.Backend = *native, .Probes = {}};
    engine->Start();

    ASSERT_TRUE(engine->Update());
    ASSERT_TRUE(engine->Draw());
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (presentation->GetDiagnostics().Submitted < 1 && std::chrono::steady_clock::now() < deadline) {
        presentation->Pump(64, 64);
        std::this_thread::yield();
    }
    ASSERT_EQ(presentation->GetDiagnostics().Submitted, 1);
    ASSERT_EQ(presentation->GetDiagnostics().Completed, 0);

    std::optional<NEngine::FrameKey> first;
    while (!first && std::chrono::steady_clock::now() < deadline) {
        first = engine->TryBeginFrame();
        std::this_thread::yield();
    }
    ASSERT_TRUE(first);
    ASSERT_TRUE(engine->CompleteUserUpdate(*first));
    ASSERT_TRUE(engine->Draw());
    constexpr std::uint64_t CYCLES = 8;
    std::vector<std::chrono::microseconds> overlaps;
    for (std::uint64_t frame = 1; frame <= CYCLES; ++frame) {
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        std::optional<NEngine::FrameKey> next;
        while (!next && std::chrono::steady_clock::now() < deadline) {
            next = engine->TryBeginFrame();
            std::this_thread::yield();
        }
        ASSERT_TRUE(next) << "Frame " << frame + 1;
        ASSERT_EQ(next->GetFrameSequence(), frame + 1);
        auto probe = std::make_shared<WorkProbe>();
        release.Probes.push_back(probe);
        ASSERT_TRUE(engine->ScheduleUserUpdate(*next, [probe] { probe->RunUpdate(); }));
        native->ActiveWork = probe.get();
        while (presentation->GetDiagnostics().Submitted < frame + 1 && std::chrono::steady_clock::now() < deadline) {
            presentation->Pump(64, 64);
            std::this_thread::yield();
        }
        native->ActiveWork = nullptr;
        ASSERT_EQ(presentation->GetDiagnostics().Submitted, frame + 1);
        ASSERT_EQ(probe->Finished.wait_for(std::chrono::seconds{2}), std::future_status::ready);
        EXPECT_GT(probe->UpdateProgress.load(), 0);
        EXPECT_GT(probe->BackendProgress.load(), 0);
        EXPECT_NE(probe->UpdateChecksum, 0);
        EXPECT_NE(probe->BackendChecksum, 0);
        EXPECT_GT(probe->UpdateProgressAtBackendEnd, probe->UpdateProgressAtBackendStart);
        const auto intersection =
                std::min(probe->UpdateEnd, probe->BackendEnd) - std::max(probe->UpdateStart, probe->BackendStart);
        EXPECT_GT(intersection, WorkProbe::Clock::duration::zero());
        overlaps.push_back(std::chrono::duration_cast<std::chrono::microseconds>(intersection));
        EXPECT_EQ(presentation->GetDiagnostics().Completed, frame - 1);
        EXPECT_EQ(native->CompletedValue, frame - 1);

        ASSERT_TRUE(engine->Draw());
        EXPECT_FALSE(engine->TryBeginFrame());
        native->CompletedValue = frame;
        presentation->Pump(0, 0);
        EXPECT_EQ(presentation->GetDiagnostics().Completed, frame);
    }
    std::cout << "Frame pipeline overlap (us), GPU N-1 pending:";
    for (std::size_t index = 0; index < overlaps.size(); ++index) {
        std::cout << ' ' << index + 1 << ':' << overlaps[index].count();
    }
    std::cout << '\n';
    native->CompletedValue = native->NextValue;
    engine->Stop();
    EXPECT_FALSE(engine->GetLastError());
}
} // namespace

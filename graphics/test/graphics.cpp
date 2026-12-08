#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <graphics/backend/backend.h>
#include <graphics/backend/factory.h>
#include <graphics/backend/readback_access.h>
#include <graphics/graphics.h>
#include <graphics/material.h>
#include <graphics/memory_budget.h>
#include <graphics/pipeline_key.h>
#include <graphics/upload.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>
#include <resources/resource_manager.h>
#include <resources/shader_artifact.h>
#include <tests/common/test_error.h>

namespace {

using NTest::ExpectError;

NGraphics::GraphicsCapabilities MakeFakeCapabilities() {
    NGraphics::GraphicsCapabilities capabilities{};
    capabilities.Presentation = true;
    capabilities.TimelineCompletion = true;
    capabilities.MaxFramesInFlight = 2;
    return capabilities;
}

struct FakeGraphicsState {
    NGraphics::GraphicsCapabilities Capabilities = MakeFakeCapabilities();
    int CreatedCount = 0;
    int DestroyedCount = 0;
    std::vector<std::pair<std::uint64_t, NGraphics::FrameSubmission>> InFlightSubmissions;
    std::vector<NGraphics::BufferDescriptor> CreatedBuffers;
    std::vector<std::pair<std::uint64_t, std::optional<std::uint64_t>>> DestroyedBuffers;
    std::vector<NGraphics::ImageDescriptor> CreatedImages;
    std::vector<std::pair<std::uint64_t, std::optional<std::uint64_t>>> DestroyedImages;
    std::vector<NGraphics::ImageViewDescriptor> CreatedImageViews;
    std::vector<std::pair<std::uint64_t, std::optional<std::uint64_t>>> DestroyedImageViews;
    std::vector<NGraphics::SamplerDescriptor> CreatedSamplers;
    std::vector<std::pair<std::uint64_t, std::optional<std::uint64_t>>> DestroyedSamplers;
    std::vector<NGraphics::GraphicsPipelineDescriptor> CreatedGraphicsPipelines;
    std::vector<std::pair<std::uint64_t, std::optional<std::uint64_t>>> DestroyedGraphicsPipelines;
    std::uint64_t NextGraphicsPipeline = 1;
    std::uint64_t NextBuffer = 1;
    std::uint64_t NextImage = 1;
    std::uint64_t NextImageView = 1;
    std::uint64_t NextSampler = 1;
    std::uint64_t NextCompletion = 1;
    std::uint64_t CompletedValue = 0;
    unsigned UploadCalls = 0;
    std::uint64_t QueueEpoch = 1;
    std::function<NGraphics::MemoryBudgetSnapshot()> SampleMemory;
};

thread_local FakeGraphicsState* g_fakeGraphicsState = nullptr;

class FakeGraphicsBackend final: public NGraphics::NBackend::IGraphicsBackend {
public:
    explicit FakeGraphicsBackend(FakeGraphicsState& state)
        : m_state(state) {
        ++m_state.CreatedCount;
    }

    ~FakeGraphicsBackend() override {
        ++m_state.DestroyedCount;
    }

    [[nodiscard]] const NGraphics::GraphicsCapabilities& GetCapabilities() const noexcept override {
        return m_state.Capabilities;
    }

    [[nodiscard]] NGraphics::MemoryBudgetSnapshot SampleMemoryBudget() const override {
        if (m_state.SampleMemory) {
            return m_state.SampleMemory();
        }
        return {};
    }

    [[nodiscard]] std::uint64_t GetGraphicsQueueEpoch() const noexcept override {
        return m_state.QueueEpoch;
    }

    [[nodiscard]] std::uint64_t SubmitFrame(NGraphics::FrameSubmission submission) override {
        const std::uint64_t completion = m_state.NextCompletion++;
        m_state.InFlightSubmissions.emplace_back(completion, std::move(submission));
        return completion;
    }

    [[nodiscard]] bool IsCompleted(std::uint64_t completionValue) const override {
        std::erase_if(m_state.InFlightSubmissions,
                      [&](const auto& entry) { return entry.first <= m_state.CompletedValue; });

        return completionValue <= m_state.CompletedValue;
    }

    [[nodiscard]] std::uint64_t UploadImages(std::span<const NGraphics::NBackend::ImageUploadCopy>) override {
        ++m_state.UploadCalls;
        return m_state.NextCompletion++;
    }

    [[nodiscard]] std::uint64_t CreateBuffer(const NGraphics::BufferDescriptor& descriptor) override {
        m_state.CreatedBuffers.push_back(descriptor);
        return m_state.NextBuffer++;
    }

    void DestroyBuffer(std::uint64_t bufferValue, std::optional<std::uint64_t> completedAfter) noexcept override {
        m_state.DestroyedBuffers.emplace_back(bufferValue, completedAfter);
    }

    [[nodiscard]] std::uint64_t CreateImage(const NGraphics::ImageDescriptor& descriptor) override {
        m_state.CreatedImages.push_back(descriptor);
        return m_state.NextImage++;
    }

    void DestroyImage(std::uint64_t imageValue, std::optional<std::uint64_t> completedAfter) noexcept override {
        m_state.DestroyedImages.emplace_back(imageValue, completedAfter);
    }

    [[nodiscard]] std::uint64_t CreateImageView(const NGraphics::ImageViewDescriptor& descriptor) override {
        m_state.CreatedImageViews.push_back(descriptor);
        return m_state.NextImageView++;
    }

    void DestroyImageView(std::uint64_t imageViewValue, std::optional<std::uint64_t> completedAfter) noexcept override {
        m_state.DestroyedImageViews.emplace_back(imageViewValue, completedAfter);
    }

    [[nodiscard]] std::uint64_t CreateSampler(const NGraphics::SamplerDescriptor& descriptor) override {
        m_state.CreatedSamplers.push_back(descriptor);
        return m_state.NextSampler++;
    }

    void DestroySampler(std::uint64_t samplerValue, std::optional<std::uint64_t> completedAfter) noexcept override {
        m_state.DestroyedSamplers.emplace_back(samplerValue, completedAfter);
    }

    [[nodiscard]] std::uint64_t
    CreateGraphicsPipeline(const NGraphics::GraphicsPipelineDescriptor& descriptor) override {
        m_state.CreatedGraphicsPipelines.push_back(descriptor);
        return m_state.NextGraphicsPipeline++;
    }

    void DestroyGraphicsPipeline(std::uint64_t pipelineValue,
                                 std::optional<std::uint64_t> completedAfter) noexcept override {
        m_state.DestroyedGraphicsPipelines.emplace_back(pipelineValue, completedAfter);
    }

private:
    FakeGraphicsState& m_state;
};

[[nodiscard]] NResources::ResourceHandle<NResources::ShaderArtifact>
PublishShaderArtifact(NResources::ResourceManager& resources,
                      NResources::EShaderStage stage,
                      std::string key,
                      std::vector<std::uint32_t> words) {
    const auto handle =
            resources.Request<NResources::ShaderArtifact>(NResources::ResourceIdentity{"shader", std::move(key)});

    if (resources.GetState(handle) == NResources::EResourceState::UNLOADED) {
        const auto operation = resources.BeginLoading(handle);
        resources.PublishReady(operation, std::make_shared<NResources::ShaderArtifact>(stage, std::move(words)));
    }

    return handle;
}

[[nodiscard]] NGraphics::Shader MakeShader(NResources::ResourceManager& resources,
                                           NResources::EShaderStage stage,
                                           std::string key,
                                           std::uint32_t payload) {
    const auto artifact =
            PublishShaderArtifact(resources, stage, std::move(key), {0x07230203U, 0x00010000U, 0U, 2U, 0U, payload});
    return NGraphics::Shader{resources, artifact};
}

[[nodiscard]] NGraphics::GraphicsPipelineDescriptor
MakeGraphicsPipelineDescriptor(NResources::ResourceManager& resources) {
    return {
            .MaterialBindings = {},
            .Shaders =
                    {
                            MakeShader(resources, NResources::EShaderStage::VERTEX, "vertex", 1U),
                            MakeShader(resources, NResources::EShaderStage::FRAGMENT, "fragment", 2U),
                    },
            .VertexLayout =
                    {
                            .Bindings =
                                    {
                                            {
                                                    .Binding = 0,
                                                    .StrideBytes = 20,
                                                    .InputRate = NGraphics::EVertexInputRate::VERTEX,
                                            },
                                    },
                            .Attributes =
                                    {
                                            {
                                                    .Location = 0,
                                                    .Binding = 0,
                                                    .Format = NGraphics::EVertexFormat::FLOAT32_3,
                                                    .OffsetBytes = 0,
                                            },
                                            {
                                                    .Location = 1,
                                                    .Binding = 0,
                                                    .Format = NGraphics::EVertexFormat::FLOAT32_2,
                                                    .OffsetBytes = 12,
                                            },
                                    },
                    },
            .Topology = NGraphics::EPrimitiveTopology::TRIANGLE_LIST,
            .RasterState =
                    {
                            .PolygonMode = NGraphics::EPolygonMode::FILL,
                            .CullMode = NGraphics::ECullMode::BACK,
                            .FrontFace = NGraphics::EFrontFace::COUNTER_CLOCKWISE,
                    },
            .DepthState =
                    {
                            .TestEnabled = false,
                            .WriteEnabled = false,
                            .CompareOperation = NGraphics::ECompareOperation::LESS,
                    },
            .ColorAttachmentFormats = {NGraphics::EPixelFormat::BGRA8_SRGB},
            .ColorBlendAttachments = {NGraphics::BlendAttachmentDescriptor{}},
            .DepthAttachmentFormat = NGraphics::EPixelFormat::UNDEFINED,
            .Samples = NGraphics::ESampleCount::X1,
    };
}

class GraphicsTest: public testing::Test {
protected:
    void SetUp() override {
        g_fakeGraphicsState = &m_state;
    }

    void TearDown() override {
        g_fakeGraphicsState = nullptr;
    }

    [[nodiscard]] static NGraphics::Graphics
    CreateGraphics(const NGraphics::RequiredGraphicsCapabilities& requiredCapabilities = {}) {
        return NGraphics::NBackend::CreateGraphicsForBackend(
                std::make_unique<FakeGraphicsBackend>(*g_fakeGraphicsState),
                requiredCapabilities);
    }

    FakeGraphicsState m_state;
    NResources::ResourceManager m_resources;
};

TEST_F(GraphicsTest, CreatesBackendAndPublishesImmutableCapabilities) {
    {
        const NGraphics::Graphics graphics = CreateGraphics();

        EXPECT_EQ(m_state.CreatedCount, 1);
        EXPECT_EQ(m_state.DestroyedCount, 0);
        EXPECT_TRUE(graphics.GetCapabilities().Presentation);
        EXPECT_TRUE(graphics.GetCapabilities().TimelineCompletion);
        EXPECT_EQ(graphics.GetCapabilities().MaxFramesInFlight, 2U);
        m_state.Capabilities.Presentation = false;
        EXPECT_TRUE(graphics.GetCapabilities().Presentation);
    }

    EXPECT_EQ(m_state.DestroyedCount, 1);
}

TEST_F(GraphicsTest, PublishesMemoryPressureAndTracksHighWaterWithinEpoch) {
    NGraphics::Graphics graphics = CreateGraphics();
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot(), nullptr);
    std::optional<std::uint64_t> used = 0;
    bool hasHeaps = true;
    m_state.SampleMemory = [&used, &hasHeaps] {
        NGraphics::MemoryBudgetSnapshot sample;
        if (hasHeaps) {
            sample.Heaps = {{.DeviceLocal = true, .BudgetBytes = 100, .Used = {.CurrentBytes = used}}};
        }
        return sample;
    };

    for (const std::uint64_t pressure: {0U, 80U, 100U}) {
        used = pressure;
        graphics.RefreshMemoryBudget();
        const std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> snapshot = graphics.GetMemoryBudgetSnapshot();
        ASSERT_NE(snapshot, nullptr);
        ASSERT_EQ(snapshot->Heaps.size(), 1U);
        const NGraphics::MemoryHeapBudget& heap = snapshot->Heaps.front();
        EXPECT_EQ(heap.BudgetBytes, 100U);
        EXPECT_EQ(heap.Used.CurrentBytes, pressure);
        EXPECT_EQ(heap.Used.HighWaterBytes, pressure);
        EXPECT_EQ(heap.Reserved.CurrentBytes, std::nullopt);
        EXPECT_EQ(snapshot->StagingPending.CurrentBytes, std::nullopt);
    }

    const std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> full = graphics.GetMemoryBudgetSnapshot();
    used.reset();
    graphics.RefreshMemoryBudget();
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot()->Heaps.front().Used.CurrentBytes, std::nullopt);
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot()->Heaps.front().Used.HighWaterBytes, 100U);

    hasHeaps = false;
    graphics.RefreshMemoryBudget();
    EXPECT_TRUE(graphics.GetMemoryBudgetSnapshot()->Heaps.empty());
    hasHeaps = true;
    used = 60;
    graphics.RefreshMemoryBudget();
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot()->Heaps.front().Used.CurrentBytes, 60U);
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot()->Heaps.front().Used.HighWaterBytes, 100U);

    ++m_state.QueueEpoch;
    used = 80;
    graphics.RefreshMemoryBudget();
    const std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> afterReset = graphics.GetMemoryBudgetSnapshot();
    EXPECT_NE(full->OwnerId, 0U);
    EXPECT_EQ(afterReset->OwnerId, full->OwnerId);
    EXPECT_EQ(afterReset->QueueEpoch, m_state.QueueEpoch);
    EXPECT_EQ(afterReset->Heaps.front().Used.HighWaterBytes, 80U);
    EXPECT_EQ(full->Heaps.front().Used.CurrentBytes, 100U);
}

TEST_F(GraphicsTest, FailedOrReentrantMemoryRefreshKeepsThePriorSnapshot) {
    NGraphics::Graphics graphics = CreateGraphics();
    m_state.SampleMemory = []() -> NGraphics::MemoryBudgetSnapshot { throw std::bad_alloc{}; };
    EXPECT_THROW(graphics.RefreshMemoryBudget(), std::bad_alloc);
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot(), nullptr);

    m_state.SampleMemory = {};
    graphics.RefreshMemoryBudget();
    const std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> previous = graphics.GetMemoryBudgetSnapshot();
    m_state.SampleMemory = [&] {
        EXPECT_EQ(graphics.GetMemoryBudgetSnapshot(), previous);
        ExpectError(NCommon::EError::INVALID_STATE, [&graphics] { graphics.RefreshMemoryBudget(); });
        ++m_state.QueueEpoch;
        NGraphics::MemoryBudgetSnapshot sample;
        sample.Persistent.CurrentBytes = 123;
        return sample;
    };
    ExpectError(NCommon::EError::INVALID_STATE, [&graphics] { graphics.RefreshMemoryBudget(); });
    EXPECT_EQ(graphics.GetMemoryBudgetSnapshot(), previous);

    m_state.SampleMemory = {};
    graphics.RefreshMemoryBudget();
    EXPECT_NE(graphics.GetMemoryBudgetSnapshot(), previous);
}

TEST_F(GraphicsTest, WorkersReadCoherentMemorySnapshotsWhileOwnerPublishes) {
    NGraphics::Graphics graphics = CreateGraphics();
    std::uint64_t current = 0;
    m_state.SampleMemory = [&current] {
        NGraphics::MemoryBudgetSnapshot sample;
        sample.Transient.CurrentBytes = current;
        sample.Persistent.CurrentBytes = 1'000 - current;
        return sample;
    };
    graphics.RefreshMemoryBudget();

    std::latch started{1};
    std::atomic<bool> coherent = true;
    std::jthread worker([&](const std::stop_token& stop) {
        ExpectError(NCommon::EError::INVALID_STATE, [&graphics] { graphics.RefreshMemoryBudget(); });
        do {
            const std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> snapshot = graphics.GetMemoryBudgetSnapshot();
            if (!snapshot || !snapshot->Transient.CurrentBytes || !snapshot->Persistent.CurrentBytes ||
                *snapshot->Transient.CurrentBytes + *snapshot->Persistent.CurrentBytes != 1'000) {
                coherent = false;
            }
            if (!started.try_wait()) {
                started.count_down();
            }
        } while (!stop.stop_requested());
    });
    started.wait();
    for (current = 1; current <= 1'000; ++current) {
        graphics.RefreshMemoryBudget();
    }
    worker.request_stop();
    worker.join();
    EXPECT_TRUE(coherent.load());
}

TEST(GraphicsMemoryBudget, CpuFallbackReportsUnavailableCounters) {
    std::shared_ptr<const NGraphics::MemoryBudgetSnapshot> snapshot;
    {
        NGraphics::Graphics graphics{NGraphics::GraphicsConfig{.RequiredCapabilities = {.Presentation = false}}};
        graphics.RefreshMemoryBudget();
        snapshot = graphics.GetMemoryBudgetSnapshot();
    }
    ASSERT_NE(snapshot, nullptr);
    EXPECT_NE(snapshot->OwnerId, 0U);
    EXPECT_TRUE(snapshot->Heaps.empty());
    EXPECT_EQ(snapshot->StagingPending.CurrentBytes, std::nullopt);
    EXPECT_EQ(snapshot->RetiredAwaitingCompletion.CurrentBytes, std::nullopt);
    EXPECT_EQ(snapshot->Transient.CurrentBytes, std::nullopt);
    EXPECT_EQ(snapshot->Persistent.CurrentBytes, std::nullopt);
}

TEST(GraphicsCapabilities, NegotiatesProfilesAndConcreteRequirements) {
    NGraphics::GraphicsCapabilities capabilities{};
    capabilities.Presentation = true;
    capabilities.TimelineCompletion = true;
    capabilities.MaxFramesInFlight = 2;
    capabilities.Formats.MaxColorAttachmentSamples = 4;
    capabilities.Formats.MaxDepthStencilAttachmentSamples = 4;
    capabilities.ShaderCompute.Compute = true;
    capabilities.ShaderCompute.MaxComputeWorkGroupInvocations = 256;
    capabilities.DrawIndirect = {.DrawIndirect = true, .DrawIndirectCount = true, .MaxDrawIndirectCount = 1024};
    capabilities.Bindings = {.StorageBuffers = true,
                             .DescriptorIndexing = true,
                             .MaxBoundDescriptorSets = 4,
                             .MaxPerStageStorageBuffers = 4};
    capabilities.Profiling.TimestampQueries = true;

    EXPECT_TRUE(NGraphics::SatisfiesRequirements(
            capabilities,
            NGraphics::MakeRequiredGraphicsCapabilities(NGraphics::EGraphicsCapabilityProfile::BASE)));
    EXPECT_TRUE(NGraphics::SatisfiesRequirements(
            capabilities,
            NGraphics::MakeRequiredGraphicsCapabilities(NGraphics::EGraphicsCapabilityProfile::ADVANCED)));
    EXPECT_TRUE(NGraphics::SatisfiesRequirements(
            capabilities,
            NGraphics::MakeRequiredGraphicsCapabilities(NGraphics::EGraphicsCapabilityProfile::HIGH_END)));

    capabilities.Bindings.DescriptorIndexing = false;
    EXPECT_FALSE(NGraphics::SatisfiesRequirements(
            capabilities,
            NGraphics::MakeRequiredGraphicsCapabilities(NGraphics::EGraphicsCapabilityProfile::HIGH_END)));
    EXPECT_TRUE(NGraphics::SatisfiesRequirements(
            capabilities,
            NGraphics::MakeRequiredGraphicsCapabilities(NGraphics::EGraphicsCapabilityProfile::ADVANCED)));
}

TEST(GraphicsCapabilities, RejectsInvalidLimitsAndMissingRequestedFeature) {
    NGraphics::GraphicsCapabilities capabilities{};
    capabilities.Presentation = true;
    capabilities.Formats.MaxColorAttachmentSamples = 1;
    capabilities.Formats.MaxDepthStencilAttachmentSamples = 1;
    capabilities.Bindings.MaxBoundDescriptorSets = 3;
    NGraphics::RequiredGraphicsCapabilities requirements{
            .Compute = true,
            .MinColorAttachmentSamples = 4,
            .MinBoundDescriptorSets = 4,
    };

    EXPECT_FALSE(NGraphics::SatisfiesRequirements(capabilities, requirements));
}

TEST_F(GraphicsTest, RejectsBackendThatDoesNotSatisfyRequiredCapabilities) {
    m_state.Capabilities.TimelineCompletion = false;

    NGraphics::RequiredGraphicsCapabilities requiredCapabilities;
    requiredCapabilities.TimelineCompletion = true;

    ExpectError(NCommon::EError::UNSUPPORTED,
                [&] { const NGraphics::Graphics graphics = CreateGraphics(requiredCapabilities); });

    EXPECT_EQ(m_state.CreatedCount, 1);
    EXPECT_EQ(m_state.DestroyedCount, 1);
}

TEST_F(GraphicsTest, SubmitsFrameAndReportsCompletionPoint) {
    NGraphics::Graphics graphics = CreateGraphics();
    NResources::ResourceManager resources;
    const auto resource = resources.Request<int>(NResources::ResourceIdentity{"test", "retained"});
    const auto operation = resources.BeginLoading(resource);

    resources.PublishReady(operation, std::make_shared<int>(7));

    std::optional<NResources::ResourceLease<int>> lease = resources.TryAcquire(resource);

    ASSERT_TRUE(lease.has_value());

    const auto completion = graphics.SubmitFrame({
            .FrameIndex = 42,
            .FrameSlotIndex = 0,
            .RequiresPresentation = true,
            .ResourceUseRecords = {lease->GetUseRecord()},
    });

    ASSERT_TRUE(completion.IsValid());
    ASSERT_EQ(m_state.InFlightSubmissions.size(), 1U);
    EXPECT_EQ(m_state.InFlightSubmissions[0].second.FrameIndex, 42U);
    EXPECT_EQ(m_state.InFlightSubmissions[0].second.FrameSlotIndex, 0U);
    EXPECT_TRUE(m_state.InFlightSubmissions[0].second.RequiresPresentation);
    ASSERT_EQ(m_state.InFlightSubmissions[0].second.ResourceUseRecords.size(), 1U);
    EXPECT_TRUE(m_state.InFlightSubmissions[0].second.ResourceUseRecords[0].IsValid());
    EXPECT_EQ(m_state.InFlightSubmissions[0].second.ResourceUseRecords[0].GetVersion(), lease->GetVersion());
    EXPECT_FALSE(graphics.IsCompleted(completion));

    m_state.CompletedValue = completion.GetValue();

    EXPECT_TRUE(graphics.IsCompleted(completion));
}

TEST_F(GraphicsTest, RetainsSubmissionResourcesUntilCompletion) {
    NGraphics::Graphics graphics = CreateGraphics();
    NResources::ResourceManager resources;
    const auto resource = resources.Request<int>(NResources::ResourceIdentity{"test", "gpu-retained"});
    const auto operation = resources.BeginLoading(resource);
    auto payload = std::make_shared<int>(9);
    const std::weak_ptr<const int> weakPayload = payload;

    resources.PublishReady(operation, payload);
    payload.reset();

    std::optional<NResources::ResourceLease<int>> lease = resources.TryAcquire(resource);

    ASSERT_TRUE(lease.has_value());

    const auto completion = graphics.SubmitFrame({
            .FrameIndex = 43,
            .FrameSlotIndex = 1,
            .RequiresPresentation = false,
            .ResourceUseRecords = {lease->GetUseRecord()},
    });

    resources.RequestUnload(resource);
    resources.CompleteUnload(resource);
    lease.reset();

    ASSERT_FALSE(weakPayload.expired());
    ASSERT_EQ(m_state.InFlightSubmissions.size(), 1U);

    EXPECT_FALSE(graphics.IsCompleted(completion));
    EXPECT_FALSE(weakPayload.expired());

    m_state.CompletedValue = completion.GetValue();

    EXPECT_TRUE(graphics.IsCompleted(completion));
    EXPECT_TRUE(weakPayload.expired());
    EXPECT_TRUE(m_state.InFlightSubmissions.empty());
}

TEST_F(GraphicsTest, RejectsPresentationSubmissionWhenBackendHasNoPresentationPath) {
    m_state.Capabilities.Presentation = false;

    NGraphics::RequiredGraphicsCapabilities requiredCapabilities;
    requiredCapabilities.Presentation = false;

    NGraphics::Graphics graphics = CreateGraphics(requiredCapabilities);

    ExpectError(NCommon::EError::UNSUPPORTED, [&] {
        (void)graphics.SubmitFrame({
                .FrameIndex = 1,
                .FrameSlotIndex = 0,
                .RequiresPresentation = true,
                .ResourceUseRecords = {},
        });
    });
}

TEST_F(GraphicsTest, RejectsFrameSlotOutsideMaxFramesInFlight) {
    NGraphics::Graphics graphics = CreateGraphics();

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.SubmitFrame({
                .FrameIndex = 1,
                .FrameSlotIndex = 2,
                .RequiresPresentation = false,
                .ResourceUseRecords = {},
        });
    });
}

TEST_F(GraphicsTest, RejectsInvalidCompletionPoint) {
    const NGraphics::Graphics graphics = CreateGraphics();

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.IsCompleted(NGraphics::CompletionPoint{}); });
}

TEST_F(GraphicsTest, RejectsCompletionPointFromAnotherGraphics) {
    NGraphics::Graphics first = CreateGraphics();

    FakeGraphicsState otherState;
    g_fakeGraphicsState = &otherState;
    NGraphics::Graphics second = CreateGraphics();
    g_fakeGraphicsState = &m_state;

    const auto completion = first.SubmitFrame({
            .FrameIndex = 1,
            .FrameSlotIndex = 0,
            .RequiresPresentation = true,
            .ResourceUseRecords = {},
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)second.IsCompleted(completion); });
}

TEST_F(GraphicsTest, CreatesBufferAndPreservesDescriptor) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::BufferDescriptor descriptor{
            .SizeBytes = 4096,
            .Usage = NGraphics::EBufferUsage::TransferDestination | NGraphics::EBufferUsage::Vertex,
            .Access = NGraphics::EBufferAccess::CpuWrite | NGraphics::EBufferAccess::GpuRead,
            .Lifetime = NGraphics::EBufferLifetime::Persistent,
    };

    const NGraphics::BufferHandle buffer = graphics.CreateBuffer(descriptor);

    ASSERT_TRUE(buffer.IsValid());
    ASSERT_EQ(m_state.CreatedBuffers.size(), 1U);
    EXPECT_EQ(m_state.CreatedBuffers[0].SizeBytes, descriptor.SizeBytes);
    EXPECT_EQ(m_state.CreatedBuffers[0].Usage, descriptor.Usage);
    EXPECT_EQ(m_state.CreatedBuffers[0].Access, descriptor.Access);
    EXPECT_EQ(m_state.CreatedBuffers[0].Lifetime, descriptor.Lifetime);
    EXPECT_EQ(graphics.GetBufferDescriptor(buffer).SizeBytes, descriptor.SizeBytes);
    EXPECT_TRUE(m_state.DestroyedBuffers.empty());
}

TEST_F(GraphicsTest, RejectsInvalidBufferDescriptor) {
    NGraphics::Graphics graphics = CreateGraphics();

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({
                .SizeBytes = 0,
                .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Vertex),
                .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({
                .SizeBytes = 1,
                .Usage = 0,
                .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({
                .SizeBytes = 1,
                .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Vertex),
                .Access = 0,
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({
                .SizeBytes = 1,
                .Usage = 0x80000000U,
                .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({
                .SizeBytes = 1,
                .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Vertex),
                .Access = 0x40000000U,
        });
    });
}

TEST_F(GraphicsTest, ValidatesStorageBufferReadWriteAccess) {
    NGraphics::Graphics graphics = CreateGraphics();
    const auto usage = NGraphics::EBufferUsage::StorageRead | NGraphics::EBufferUsage::StorageWrite;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({.SizeBytes = 64,
                                     .Usage = usage,
                                     .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead)});
    });
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateBuffer({.SizeBytes = 64,
                                     .Usage = usage,
                                     .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuWrite)});
    });
    const auto buffer = graphics.CreateBuffer({
            .SizeBytes = 64,
            .Usage = usage,
            .Access = NGraphics::EBufferAccess::GpuRead | NGraphics::EBufferAccess::GpuWrite,
    });
    EXPECT_TRUE(buffer.IsValid());
    ASSERT_EQ(m_state.CreatedBuffers.size(), 1U);
}

TEST_F(GraphicsTest, DestroysBufferAfterCompletionPoint) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::BufferHandle buffer = graphics.CreateBuffer({
            .SizeBytes = 16,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Storage),
            .Access = NGraphics::EBufferAccess::GpuRead | NGraphics::EBufferAccess::GpuWrite,
            .Lifetime = NGraphics::EBufferLifetime::FrameLocal,
    });

    const NGraphics::CompletionPoint completion = graphics.SubmitFrame({
            .FrameIndex = 7,
            .RequiresPresentation = false,
            .ResourceUseRecords = {},
    });

    graphics.DestroyBuffer(buffer, completion);

    ASSERT_EQ(m_state.DestroyedBuffers.size(), 1U);
    EXPECT_EQ(m_state.DestroyedBuffers[0].first, buffer.GetValue());
    ASSERT_TRUE(m_state.DestroyedBuffers[0].second.has_value());
    EXPECT_EQ(*m_state.DestroyedBuffers[0].second, completion.GetValue());
}

TEST_F(GraphicsTest, UploadRejectsMalformedSubresourcesBeforeBackendAdmission) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::ImageDescriptor descriptor{
            .Extent = {.Width = 8, .Height = 6},
            .MipLevels = 3,
            .ArrayLayers = 16,
            .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::Sampled,
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite),
    };
    const NGraphics::ImageHandle image = graphics.CreateImage(descriptor);
    const std::array<std::byte, 128> bytes{};
    const NGraphics::ImageUpload upload{
            .Destination = image,
            .Bytes = bytes,
            .Region = {.MipLevel = 1,
                       .ArrayLayer = 15,
                       .Width = 2,
                       .Height = 3,
                       .SourceOffsetBytes = 4,
                       .RowPitchBytes = 12},
    };
    EXPECT_TRUE(graphics.UploadImages({&upload, 1}).IsValid());
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages({}); });

    const std::array invalidRegions{
            NGraphics::ImageUploadRegion{.MipLevel = 3, .Width = 1, .Height = 1},
            NGraphics::ImageUploadRegion{.ArrayLayer = 16, .Width = 1, .Height = 1},
            NGraphics::ImageUploadRegion{.Aspect = NGraphics::EImageAspect::Depth, .Width = 1, .Height = 1},
            NGraphics::ImageUploadRegion{.MipLevel = 1, .OffsetX = 3, .Width = 2, .Height = 1},
            NGraphics::ImageUploadRegion{.Width = 0, .Height = 1},
            NGraphics::ImageUploadRegion{.Width = 1, .Height = 1, .SourceOffsetBytes = 2},
            NGraphics::ImageUploadRegion{.Width = 1, .Height = 1, .SourceOffsetBytes = bytes.size()},
            NGraphics::ImageUploadRegion{.Width = 2, .Height = 2, .RowPitchBytes = 4},
            NGraphics::ImageUploadRegion{.Width = 2, .Height = 2, .RowPitchBytes = 13},
            NGraphics::ImageUploadRegion{.Width = 1, .Height = 2, .RowPitchBytes = bytes.size()},
    };
    for (const NGraphics::ImageUploadRegion& region: invalidRegions) {
        NGraphics::ImageUpload invalid = upload;
        invalid.Region = region;
        ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages({&invalid, 1}); });
    }

    std::array copies{upload, upload};
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages(copies); });
    copies[1].Region.OffsetX = 2;
    EXPECT_TRUE(graphics.UploadImages(copies).IsValid());
    copies[1].FinalUsage = NGraphics::EImageUploadUsage::TRANSFER_DESTINATION;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages(copies); });
    copies[1].FinalUsage = NGraphics::EImageUploadUsage::UNDEFINED;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages(copies); });

    NGraphics::ImageDescriptor unsupported = descriptor;
    unsupported.Format = static_cast<NGraphics::EImageFormat>(99);
    NGraphics::ImageUpload invalid = upload;
    invalid.Destination = graphics.CreateImage(unsupported);
    ExpectError(NCommon::EError::UNSUPPORTED, [&] { (void)graphics.UploadImages({&invalid, 1}); });
    ++m_state.Capabilities.DeviceEpoch;
    ExpectError(NCommon::EError::INVALID_STATE, [&] { (void)graphics.UploadImages({&upload, 1}); });
    --m_state.Capabilities.DeviceEpoch;
    graphics.DestroyImage(image);
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages({&upload, 1}); });
    EXPECT_EQ(m_state.UploadCalls, 2U);
}

TEST_F(GraphicsTest, UploadValidatesCompressedBlockEdgesAndPitch) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::ImageHandle image = graphics.CreateImage({
            .Extent = {.Width = 7, .Height = 5},
            .Format = NGraphics::EImageFormat::BC1_RGBA_UNORM,
            .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::Sampled,
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite),
    });
    const std::array<std::byte, 40> bytes{};
    NGraphics::ImageUpload upload{
            .Destination = image,
            .Bytes = bytes,
            .Region = {.OffsetX = 4, .Width = 3, .Height = 5, .SourceOffsetBytes = 8, .RowPitchBytes = 24},
    };
    EXPECT_TRUE(graphics.UploadImages({&upload, 1}).IsValid());
    upload.Region.OffsetX = 3;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages({&upload, 1}); });
    upload.Region.OffsetX = 4;
    upload.Region.Height = 3;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages({&upload, 1}); });
    upload.Region.Height = 5;
    upload.Region.RowPitchBytes = 12;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.UploadImages({&upload, 1}); });
    EXPECT_EQ(m_state.UploadCalls, 1U);
}

TEST(GraphicsReadback, StandaloneGraphicsReportsStructuredUnsupported) {
    NGraphics::Graphics graphics{NGraphics::GraphicsConfig{.RequiredCapabilities = {.Presentation = false}}};
    ExpectError(NCommon::EError::UNSUPPORTED, [&] { (void)graphics.ReadBuffer({}, {.SizeBytes = 1}); });
    ExpectError(NCommon::EError::UNSUPPORTED, [&] { (void)graphics.ReadImage({}, {}); });
    ExpectError(NCommon::EError::UNSUPPORTED, [&] { graphics.PollReadbacks(); });
}

TEST_F(GraphicsTest, ReadbackResolutionUsesTheIssuingBackendAndCurrentGeneration) {
    auto backend = std::make_unique<FakeGraphicsBackend>(m_state);
    const FakeGraphicsBackend& owner = *backend;
    NGraphics::Graphics graphics = NGraphics::NBackend::CreateGraphicsForBackend(std::move(backend), {});
    const FakeGraphicsBackend foreign{m_state};
    const NGraphics::BufferDescriptor bufferDescriptor{
            .SizeBytes = 4,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::TransferSource),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
    };
    const NGraphics::ImageDescriptor imageDescriptor{
            .Extent = {.Width = 1, .Height = 1},
            .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::TransferSource),
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
    };
    const NGraphics::BufferHandle oldBuffer = graphics.CreateBuffer(bufferDescriptor);
    const NGraphics::ImageHandle oldImage = graphics.CreateImage(imageDescriptor);
    graphics.DestroyBuffer(oldBuffer);
    graphics.DestroyImage(oldImage);
    m_state.NextBuffer = oldBuffer.GetValue();
    m_state.NextImage = oldImage.GetValue();
    const NGraphics::BufferHandle buffer = graphics.CreateBuffer(bufferDescriptor);
    const NGraphics::ImageHandle image = graphics.CreateImage(imageDescriptor);
    EXPECT_EQ(NGraphics::NBackend::ReadbackAccess::ResolveBuffer(graphics, owner, buffer), oldBuffer.GetValue());
    EXPECT_EQ(NGraphics::NBackend::ReadbackAccess::ResolveImage(graphics, owner, image), oldImage.GetValue());
    EXPECT_THROW((void)NGraphics::NBackend::ReadbackAccess::ResolveBuffer(graphics, owner, oldBuffer),
                 NCommon::Exception);
    EXPECT_THROW((void)NGraphics::NBackend::ReadbackAccess::ResolveImage(graphics, owner, oldImage),
                 NCommon::Exception);
    EXPECT_THROW((void)NGraphics::NBackend::ReadbackAccess::ResolveBuffer(graphics, foreign, buffer),
                 NCommon::Exception);
    EXPECT_THROW((void)NGraphics::NBackend::ReadbackAccess::ResolveImage(graphics, foreign, image), NCommon::Exception);
}

TEST_F(GraphicsTest, RejectsInvalidForeignAndStaleBufferHandles) {
    NGraphics::Graphics graphics = CreateGraphics();

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { graphics.DestroyBuffer(NGraphics::BufferHandle{}); });

    const NGraphics::BufferHandle buffer = graphics.CreateBuffer({
            .SizeBytes = 32,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Uniform),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
    });

    FakeGraphicsState otherState;
    g_fakeGraphicsState = &otherState;
    NGraphics::Graphics other = CreateGraphics();
    g_fakeGraphicsState = &m_state;

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { other.DestroyBuffer(buffer); });

    graphics.DestroyBuffer(buffer);

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.GetBufferDescriptor(buffer); });
}

TEST_F(GraphicsTest, RollsBackBackendBufferWhenPublicationFails) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::BufferHandle first = graphics.CreateBuffer({
            .SizeBytes = 32,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Uniform),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
    });

    m_state.NextBuffer = first.GetValue();

    ExpectError(NCommon::EError::INVALID_STATE, [&] {
        (void)graphics.CreateBuffer({
                .SizeBytes = 64,
                .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Storage),
                .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
        });
    });

    ASSERT_EQ(m_state.DestroyedBuffers.size(), 1U);
    EXPECT_EQ(m_state.DestroyedBuffers[0].first, first.GetValue());
    EXPECT_FALSE(m_state.DestroyedBuffers[0].second.has_value());
    EXPECT_EQ(graphics.GetBufferDescriptor(first).SizeBytes, 32U);
}

TEST_F(GraphicsTest, ReturnsBufferDescriptorByValue) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::BufferHandle buffer = graphics.CreateBuffer({
            .SizeBytes = 256,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::Vertex),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead),
    });

    const NGraphics::BufferDescriptor descriptor = graphics.GetBufferDescriptor(buffer);

    graphics.DestroyBuffer(buffer);

    EXPECT_EQ(descriptor.SizeBytes, 256U);
    EXPECT_EQ(descriptor.Usage, NGraphics::BufferUsage(NGraphics::EBufferUsage::Vertex));
    EXPECT_EQ(descriptor.Access, NGraphics::BufferAccess(NGraphics::EBufferAccess::GpuRead));
}

TEST_F(GraphicsTest, RejectsForeignCompletionForDeferredBufferDestruction) {
    NGraphics::Graphics graphics = CreateGraphics();

    FakeGraphicsState otherState;
    g_fakeGraphicsState = &otherState;
    NGraphics::Graphics other = CreateGraphics();
    g_fakeGraphicsState = &m_state;

    const NGraphics::CompletionPoint otherCompletion = other.SubmitFrame({
            .FrameIndex = 1,
            .RequiresPresentation = false,
            .ResourceUseRecords = {},
    });

    const NGraphics::BufferHandle buffer = graphics.CreateBuffer({
            .SizeBytes = 8,
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::TransferSource),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::CpuRead),
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { graphics.DestroyBuffer(buffer, otherCompletion); });
    EXPECT_EQ(m_state.DestroyedBuffers.size(), 0U);
}

TEST_F(GraphicsTest, CreatesImageViewAndSamplerAndPreservesDescriptors) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::ImageDescriptor imageDescriptor{
            .Extent = {.Width = 128, .Height = 64, .Depth = 1},
            .MipLevels = 4,
            .ArrayLayers = 1,
            .Format = NGraphics::EImageFormat::RGBA8_UNORM,
            .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::Sampled,
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
            .Lifetime = NGraphics::EImageLifetime::Persistent,
    };

    const NGraphics::ImageHandle image = graphics.CreateImage(imageDescriptor);
    const NGraphics::ImageViewDescriptor viewDescriptor{
            .Image = image,
            .Format = NGraphics::EImageFormat::RGBA8_UNORM,
            .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
            .BaseMipLevel = 1,
            .LevelCount = 2,
            .BaseArrayLayer = 0,
            .LayerCount = 1,
    };
    const NGraphics::SamplerDescriptor samplerDescriptor{
            .MinFilter = NGraphics::ESamplerFilter::Nearest,
            .MagFilter = NGraphics::ESamplerFilter::Linear,
            .AddressModeU = NGraphics::ESamplerAddressMode::Repeat,
            .AddressModeV = NGraphics::ESamplerAddressMode::ClampToEdge,
            .AddressModeW = NGraphics::ESamplerAddressMode::ClampToBorder,
            .MinLod = 0.0F,
            .MaxLod = 4.0F,
    };

    const NGraphics::ImageViewHandle view = graphics.CreateImageView(viewDescriptor);
    const NGraphics::SamplerHandle sampler = graphics.CreateSampler(samplerDescriptor);

    ASSERT_TRUE(image.IsValid());
    ASSERT_TRUE(view.IsValid());
    ASSERT_TRUE(sampler.IsValid());
    ASSERT_EQ(m_state.CreatedImages.size(), 1U);
    ASSERT_EQ(m_state.CreatedImageViews.size(), 1U);
    ASSERT_EQ(m_state.CreatedSamplers.size(), 1U);
    EXPECT_EQ(m_state.CreatedImages[0].Extent.Width, 128U);
    EXPECT_EQ(m_state.CreatedImages[0].MipLevels, 4U);
    EXPECT_EQ(m_state.CreatedImageViews[0].Image, image);
    EXPECT_EQ(m_state.CreatedSamplers[0].MaxLod, 4.0F);
    EXPECT_EQ(graphics.GetImageDescriptor(image).ArrayLayers, 1U);
    EXPECT_EQ(graphics.GetImageViewDescriptor(view).BaseMipLevel, 1U);
    EXPECT_EQ(graphics.GetSamplerDescriptor(sampler).AddressModeV, NGraphics::ESamplerAddressMode::ClampToEdge);
    EXPECT_TRUE(m_state.DestroyedImages.empty());
    EXPECT_TRUE(m_state.DestroyedImageViews.empty());
    EXPECT_TRUE(m_state.DestroyedSamplers.empty());
}

TEST_F(GraphicsTest, RejectsInvalidImageDescriptors) {
    NGraphics::Graphics graphics = CreateGraphics();

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 0, .Height = 1, .Depth = 1},
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 1},
                .MipLevels = 0,
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 1},
                .MipLevels = 2,
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    (void)graphics.CreateImage({
            .Extent = {.Width = 4, .Height = 4, .Depth = 1},
            .MipLevels = 3,
            .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 4, .Height = 4, .Depth = 1},
                .MipLevels = 4,
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 2},
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 1},
                .ArrayLayers = 2,
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
                .CubeCompatible = true,
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 1},
                .Usage = 0,
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 1},
                .Usage = 0x80000000U,
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({
                .Extent = {.Width = 1, .Height = 1, .Depth = 1},
                .Format = NGraphics::EImageFormat::D32_FLOAT,
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::ColorAttachment),
                .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite),
        });
    });
}

TEST_F(GraphicsTest, ValidatesStorageImageReadWriteAccess) {
    NGraphics::Graphics graphics = CreateGraphics();
    const auto usage = NGraphics::EImageUsage::StorageRead | NGraphics::EImageUsage::StorageWrite;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({.Extent = {.Width = 4, .Height = 4, .Depth = 1},
                                    .Usage = usage,
                                    .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead)});
    });
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImage({.Extent = {.Width = 4, .Height = 4, .Depth = 1},
                                    .Usage = usage,
                                    .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite)});
    });
    const auto image = graphics.CreateImage({
            .Extent = {.Width = 4, .Height = 4, .Depth = 1},
            .Usage = usage,
            .Access = NGraphics::EImageAccess::GpuRead | NGraphics::EImageAccess::GpuWrite,
    });
    EXPECT_TRUE(image.IsValid());
    ASSERT_EQ(m_state.CreatedImages.size(), 1U);
}

TEST_F(GraphicsTest, RejectsInvalidImageViewBindings) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::ImageHandle image = graphics.CreateImage({
            .Extent = {.Width = 4, .Height = 4, .Depth = 1},
            .MipLevels = 2,
            .ArrayLayers = 1,
            .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImageView({
                .Image = image,
                .Format = NGraphics::EImageFormat::RGBA8_UNORM,
                .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Depth),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImageView({
                .Image = image,
                .Format = NGraphics::EImageFormat::BGRA8_UNORM,
                .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImageView({
                .Image = image,
                .Format = NGraphics::EImageFormat::RGBA8_UNORM,
                .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
                .BaseMipLevel = 1,
                .LevelCount = 2,
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateImageView({
                .Image = image,
                .Format = NGraphics::EImageFormat::RGBA8_UNORM,
                .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
                .LayerCount = 2,
        });
    });
}

TEST_F(GraphicsTest, TracksImageResourceLifetimeAndRejectsStaleHandles) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::ImageHandle image = graphics.CreateImage({
            .Extent = {.Width = 8, .Height = 8, .Depth = 1},
            .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::Sampled,
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
            .Lifetime = NGraphics::EImageLifetime::FrameLocal,
    });
    const NGraphics::ImageViewHandle view = graphics.CreateImageView({
            .Image = image,
            .Format = NGraphics::EImageFormat::RGBA8_UNORM,
            .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
    });
    const NGraphics::SamplerHandle sampler = graphics.CreateSampler({});
    const NGraphics::CompletionPoint completion = graphics.SubmitFrame({
            .FrameIndex = 11,
            .RequiresPresentation = false,
            .ResourceUseRecords = {},
    });

    graphics.DestroyImageView(view, completion);
    graphics.DestroySampler(sampler, completion);
    graphics.DestroyImage(image, completion);

    ASSERT_EQ(m_state.DestroyedImageViews.size(), 1U);
    ASSERT_EQ(m_state.DestroyedSamplers.size(), 1U);
    ASSERT_EQ(m_state.DestroyedImages.size(), 1U);
    EXPECT_EQ(*m_state.DestroyedImageViews[0].second, completion.GetValue());
    EXPECT_EQ(*m_state.DestroyedSamplers[0].second, completion.GetValue());
    EXPECT_EQ(*m_state.DestroyedImages[0].second, completion.GetValue());

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.GetImageViewDescriptor(view); });
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.GetSamplerDescriptor(sampler); });
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.GetImageDescriptor(image); });
}

TEST_F(GraphicsTest, RejectsForeignImageAndSamplerHandles) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::ImageHandle image = graphics.CreateImage({
            .Extent = {.Width = 8, .Height = 8, .Depth = 1},
            .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
    });
    const NGraphics::SamplerHandle sampler = graphics.CreateSampler({});

    FakeGraphicsState otherState;
    g_fakeGraphicsState = &otherState;
    NGraphics::Graphics other = CreateGraphics();
    g_fakeGraphicsState = &m_state;

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { other.DestroyImage(image); });
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { other.DestroySampler(sampler); });
}

TEST_F(GraphicsTest, RejectsDestroyingImageWithLiveViews) {
    NGraphics::Graphics graphics = CreateGraphics();

    const NGraphics::ImageHandle image = graphics.CreateImage({
            .Extent = {.Width = 8, .Height = 8, .Depth = 1},
            .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::Sampled),
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead),
    });
    const NGraphics::ImageViewHandle view = graphics.CreateImageView({
            .Image = image,
            .Format = NGraphics::EImageFormat::RGBA8_UNORM,
            .Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color),
    });

    ExpectError(NCommon::EError::INVALID_STATE, [&] { graphics.DestroyImage(image); });

    graphics.DestroyImageView(view);
    graphics.DestroyImage(image);

    EXPECT_EQ(m_state.DestroyedImageViews.size(), 1U);
    EXPECT_EQ(m_state.DestroyedImages.size(), 1U);
}

TEST_F(GraphicsTest, RejectsInvalidSamplerDescriptor) {
    NGraphics::Graphics graphics = CreateGraphics();

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateSampler({
                .MinLod = 2.0F,
                .MaxLod = 1.0F,
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateSampler({
                .MinLod = std::numeric_limits<float>::quiet_NaN(),
                .MaxLod = 1.0F,
        });
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        (void)graphics.CreateSampler({
                .MinLod = 0.0F,
                .MaxLod = std::numeric_limits<float>::infinity(),
        });
    });
}

TEST_F(GraphicsTest, CreatesMaterialAndPreservesBindingDescriptors) {
    const NGraphics::Material material{
            NResources::ResourceIdentity{"pipeline", "textured"},
            {
                    {
                            .Binding = 0,
                            .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                            .Visibility = NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Vertex),
                    },
                    {
                            .Binding = 1,
                            .Type = NGraphics::EMaterialBindingType::CombinedImageSampler,
                            .Visibility = NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Fragment),
                    },
            },
            {
                    {
                            .Binding = 0,
                            .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                            .Buffer =
                                    {
                                            .Resource = NResources::ResourceIdentity{"buffer", "camera"},
                                            .SizeBytes = 256,
                                    },
                            .Image = {},
                            .Sampler = {},
                            .CombinedImageSampler = {},
                    },
                    {
                            .Binding = 1,
                            .Type = NGraphics::EMaterialBindingType::CombinedImageSampler,
                            .Buffer = {},
                            .Image = {},
                            .Sampler = {},
                            .CombinedImageSampler =
                                    {
                                            .Image = NResources::ResourceIdentity{"image", "albedo"},
                                            .Sampler = NResources::ResourceIdentity{"sampler", "linear"},
                                    },
                    },
            },
    };

    EXPECT_EQ(material.GetPipeline(), (NResources::ResourceIdentity{"pipeline", "textured"}));
    ASSERT_EQ(material.GetLayout().size(), 2U);
    EXPECT_EQ(material.GetLayout()[1].Binding, 1U);
    EXPECT_EQ(material.GetLayout()[1].Type, NGraphics::EMaterialBindingType::CombinedImageSampler);
    ASSERT_EQ(material.GetBindings().size(), 2U);
    EXPECT_EQ(material.GetBindings()[0].Buffer.Resource, (NResources::ResourceIdentity{"buffer", "camera"}));
    EXPECT_EQ(material.GetBindings()[0].Buffer.SizeBytes, 256U);
    EXPECT_EQ(material.GetBindings()[1].CombinedImageSampler.Image, (NResources::ResourceIdentity{"image", "albedo"}));
    EXPECT_EQ(material.GetBindings()[1].CombinedImageSampler.Sampler,
              (NResources::ResourceIdentity{"sampler", "linear"}));
}

TEST_F(GraphicsTest, RejectsInvalidMaterialDescriptors) {
    const std::vector<NGraphics::MaterialBindingLayoutEntry> layout{
            {
                    .Binding = 0,
                    .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                    .Visibility = NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Vertex),
            },
    };
    const std::vector<NGraphics::MaterialBinding> bindings{
            {
                    .Binding = 0,
                    .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                    .Buffer =
                            {
                                    .Resource = NResources::ResourceIdentity{"buffer", "camera"},
                                    .SizeBytes = 64,
                            },
                    .Image = {},
                    .Sampler = {},
                    .CombinedImageSampler = {},
            },
    };

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { const NGraphics::Material material{{}, layout, bindings}; });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{NResources::ResourceIdentity{"shader", "wrong"}, layout, bindings};
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "duplicate-layout"},
                {layout[0], layout[0]},
                bindings,
        };
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "array"},
                {
                        {
                                .Binding = 0,
                                .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                                .Visibility = NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Vertex),
                                .Count = 2,
                        },
                },
                bindings,
        };
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "missing"},
                layout,
                {},
        };
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "type-mismatch"},
                layout,
                {
                        {
                                .Binding = 0,
                                .Type = NGraphics::EMaterialBindingType::Sampler,
                                .Buffer = {},
                                .Image = {},
                                .Sampler = {},
                                .CombinedImageSampler = {},
                        },
                },
        };
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "invalid-buffer"},
                layout,
                {
                        {
                                .Binding = 0,
                                .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                                .Buffer =
                                        {
                                                .Resource = NResources::ResourceIdentity{"buffer", "camera"},
                                                .SizeBytes = 0,
                                        },
                                .Image = {},
                                .Sampler = {},
                                .CombinedImageSampler = {},
                        },
                },
        };
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "wrong-resource-class"},
                layout,
                {
                        {
                                .Binding = 0,
                                .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                                .Buffer =
                                        {
                                                .Resource = NResources::ResourceIdentity{"image", "camera"},
                                                .SizeBytes = 64,
                                        },
                                .Image = {},
                                .Sampler = {},
                                .CombinedImageSampler = {},
                        },
                },
        };
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] {
        const NGraphics::Material material{
                NResources::ResourceIdentity{"pipeline", "range-overflow"},
                layout,
                {
                        {
                                .Binding = 0,
                                .Type = NGraphics::EMaterialBindingType::UniformBuffer,
                                .Buffer =
                                        {
                                                .Resource = NResources::ResourceIdentity{"buffer", "camera"},
                                                .OffsetBytes = std::numeric_limits<std::uint64_t>::max(),
                                                .SizeBytes = 1,
                                        },
                                .Image = {},
                                .Sampler = {},
                                .CombinedImageSampler = {},
                        },
                },
        };
    });
}

TEST_F(GraphicsTest, GraphicsPipelineDescriptorEqualityAndHashAreStable) {
    const NGraphics::GraphicsPipelineDescriptor first = MakeGraphicsPipelineDescriptor(m_resources);
    NGraphics::GraphicsPipelineDescriptor second = first;

    EXPECT_EQ(first, second);
    EXPECT_EQ(NGraphics::HashGraphicsPipelineDescriptor(first), NGraphics::HashGraphicsPipelineDescriptor(second));

    std::swap(second.Shaders[0], second.Shaders[1]);

    EXPECT_EQ(first, second);
    EXPECT_EQ(NGraphics::HashGraphicsPipelineDescriptor(first), NGraphics::HashGraphicsPipelineDescriptor(second));

    second.Topology = NGraphics::EPrimitiveTopology::LINE_LIST;

    EXPECT_NE(first, second);
    EXPECT_NE(NGraphics::HashGraphicsPipelineDescriptor(first), NGraphics::HashGraphicsPipelineDescriptor(second));
}

TEST_F(GraphicsTest, GraphicsPipelineVertexBindingOrderDoesNotAffectIdentity) {
    NGraphics::GraphicsPipelineDescriptor first = MakeGraphicsPipelineDescriptor(m_resources);
    first.VertexLayout.Bindings.push_back({
            .Binding = 1,
            .StrideBytes = 16,
            .InputRate = NGraphics::EVertexInputRate::INSTANCE,
    });
    NGraphics::GraphicsPipelineDescriptor second = first;

    std::swap(second.VertexLayout.Bindings[0], second.VertexLayout.Bindings[1]);

    EXPECT_NO_THROW(NGraphics::ValidateGraphicsPipelineDescriptor(first));
    EXPECT_NO_THROW(NGraphics::ValidateGraphicsPipelineDescriptor(second));
    EXPECT_EQ(first, second);
    EXPECT_EQ(NGraphics::HashGraphicsPipelineDescriptor(first), NGraphics::HashGraphicsPipelineDescriptor(second));
}

TEST_F(GraphicsTest, GraphicsPipelineVertexAttributeOrderDoesNotAffectIdentity) {
    const NGraphics::GraphicsPipelineDescriptor first = MakeGraphicsPipelineDescriptor(m_resources);
    NGraphics::GraphicsPipelineDescriptor second = first;

    std::swap(second.VertexLayout.Attributes[0], second.VertexLayout.Attributes[1]);

    EXPECT_NO_THROW(NGraphics::ValidateGraphicsPipelineDescriptor(first));
    EXPECT_NO_THROW(NGraphics::ValidateGraphicsPipelineDescriptor(second));
    EXPECT_EQ(first, second);
    EXPECT_EQ(NGraphics::HashGraphicsPipelineDescriptor(first), NGraphics::HashGraphicsPipelineDescriptor(second));
}

TEST_F(GraphicsTest, PipelineKeyOwnsCanonicalDescriptorAndUsesCollisionSafeEquality) {
    NGraphics::GraphicsPipelineDescriptor descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    const NGraphics::PipelineKey first{descriptor};
    std::swap(descriptor.Shaders[0], descriptor.Shaders[1]);
    std::swap(descriptor.VertexLayout.Attributes[0], descriptor.VertexLayout.Attributes[1]);
    const NGraphics::PipelineKey reordered{descriptor};
    EXPECT_EQ(first, reordered);
    EXPECT_EQ(first.GetHash(), reordered.GetHash());
    descriptor.Topology = NGraphics::EPrimitiveTopology::LINE_LIST;
    const NGraphics::PipelineKey changed{descriptor};
    EXPECT_NE(first, changed);
    EXPECT_EQ(first.GetDescriptor().Topology, NGraphics::EPrimitiveTopology::TRIANGLE_LIST);

    struct CollidingHash {
        std::size_t operator()(const NGraphics::PipelineKey&) const noexcept {
            return 0;
        }
    };
    std::unordered_map<NGraphics::PipelineKey, int, CollidingHash> entries;
    entries.emplace(first, 1);
    entries.emplace(changed, 2);
    EXPECT_EQ(entries.at(reordered), 1);
    EXPECT_EQ(entries.at(changed), 2);
    EXPECT_EQ(entries.size(), 2U);
}

TEST_F(GraphicsTest, PipelineKeySeparatesEveryFixedFunctionField) {
    const NGraphics::GraphicsPipelineDescriptor descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    const NGraphics::PipelineKey baseline{descriptor};
    const auto check = [&](const auto& mutate) {
        NGraphics::GraphicsPipelineDescriptor variant = descriptor;
        mutate(variant);
        const NGraphics::PipelineKey key{variant};
        EXPECT_NE(key, baseline);
        EXPECT_NE(key.GetHash(), baseline.GetHash());
    };
    check([](auto& value) { ++value.VertexLayout.Bindings[0].StrideBytes; });
    check([](auto& value) { value.VertexLayout.Bindings[0].InputRate = NGraphics::EVertexInputRate::INSTANCE; });
    check([](auto& value) { value.VertexLayout.Attributes[0].Format = NGraphics::EVertexFormat::FLOAT32; });
    check([](auto& value) {
        ++value.VertexLayout.Attributes[0].Location;
        ++value.VertexLayout.Attributes[0].Location;
    });
    check([](auto& value) { value.RasterState.PolygonMode = NGraphics::EPolygonMode::LINE; });
    check([](auto& value) { value.RasterState.CullMode = NGraphics::ECullMode::NONE; });
    check([](auto& value) { value.RasterState.FrontFace = NGraphics::EFrontFace::CLOCKWISE; });
    check([](auto& value) { value.DepthAttachmentFormat = NGraphics::EPixelFormat::D32_FLOAT; });
    check([](auto& value) {
        value.DepthAttachmentFormat = NGraphics::EPixelFormat::D32_FLOAT;
        value.DepthState.TestEnabled = true;
    });
    check([](auto& value) {
        value.DepthAttachmentFormat = NGraphics::EPixelFormat::D32_FLOAT;
        value.DepthState.WriteEnabled = true;
    });
    check([](auto& value) { value.DepthState.CompareOperation = NGraphics::ECompareOperation::GREATER; });
    check([](auto& value) { value.ColorBlendAttachments[0].Enabled = true; });
    check([](auto& value) { value.ColorBlendAttachments[0].SourceColorFactor = NGraphics::EBlendFactor::ZERO; });
    check([](auto& value) { value.ColorBlendAttachments[0].DestinationColorFactor = NGraphics::EBlendFactor::ONE; });
    check([](auto& value) { value.ColorBlendAttachments[0].ColorOperation = NGraphics::EBlendOperation::MAXIMUM; });
    check([](auto& value) { value.ColorBlendAttachments[0].SourceAlphaFactor = NGraphics::EBlendFactor::ZERO; });
    check([](auto& value) { value.ColorBlendAttachments[0].DestinationAlphaFactor = NGraphics::EBlendFactor::ONE; });
    check([](auto& value) { value.ColorBlendAttachments[0].AlphaOperation = NGraphics::EBlendOperation::MINIMUM; });
    check([](auto& value) { value.ColorBlendAttachments[0].WriteMask = 0; });
    check([](auto& value) { value.ColorAttachmentFormats[0] = NGraphics::EPixelFormat::BGRA8_UNORM; });
    check([](auto& value) { value.Samples = NGraphics::ESampleCount::X2; });
}

TEST_F(GraphicsTest, PipelineKeyRejectsInvalidInputBeforeCacheAdmission) {
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [] { const NGraphics::PipelineKey key{{}}; });
}

TEST_F(GraphicsTest, AcceptsDepthOnlyGraphicsPipelineWithoutFragmentShader) {
    NGraphics::GraphicsPipelineDescriptor descriptor = MakeGraphicsPipelineDescriptor(m_resources);

    descriptor.Shaders.pop_back();
    descriptor.ColorAttachmentFormats.clear();
    descriptor.ColorBlendAttachments.clear();
    descriptor.DepthAttachmentFormat = NGraphics::EPixelFormat::D32_FLOAT;
    descriptor.DepthState.TestEnabled = true;
    descriptor.DepthState.WriteEnabled = true;

    EXPECT_NO_THROW(NGraphics::ValidateGraphicsPipelineDescriptor(descriptor));
}

TEST_F(GraphicsTest, ShaderKeepsResourceIdentityAndArtifactSnapshot) {
    const auto handle = PublishShaderArtifact(m_resources,
                                              NResources::EShaderStage::VERTEX,
                                              "snapshot",
                                              {0x07230203U, 0x00010000U, 0U, 2U, 0U, 3U});
    const NGraphics::Shader first{m_resources, handle};

    EXPECT_EQ(first.GetArtifactResource(), handle);
    EXPECT_EQ(first.GetArtifactIdentity(), NResources::ResourceIdentity("shader", "snapshot"));
    EXPECT_EQ(first.GetArtifact()->GetStage(), NResources::EShaderStage::VERTEX);
    EXPECT_EQ(first.GetArtifact()->GetWords().back(), 3U);

    m_resources.RequestUnload(handle);
    m_resources.CompleteUnload(handle);

    EXPECT_EQ(first.GetArtifact()->GetWords().back(), 3U);
    ExpectError(NCommon::EError::INVALID_STATE, [&] { const NGraphics::Shader unavailable{m_resources, handle}; });

    const auto operation = m_resources.BeginLoading(handle);
    m_resources.PublishReady(operation,
                             std::make_shared<NResources::ShaderArtifact>(
                                     NResources::EShaderStage::VERTEX,
                                     std::vector<std::uint32_t>{0x07230203U, 0x00010000U, 0U, 2U, 0U, 4U}));

    const NGraphics::Shader second{m_resources, handle};
    NGraphics::GraphicsPipelineDescriptor firstDescriptor = MakeGraphicsPipelineDescriptor(m_resources);
    NGraphics::GraphicsPipelineDescriptor secondDescriptor = firstDescriptor;
    firstDescriptor.Shaders[0] = first;
    secondDescriptor.Shaders[0] = second;

    EXPECT_NE(first, second);
    EXPECT_NE(NGraphics::PipelineKey{firstDescriptor}, NGraphics::PipelineKey{secondDescriptor});
    EXPECT_NE(NGraphics::HashGraphicsPipelineDescriptor(firstDescriptor),
              NGraphics::HashGraphicsPipelineDescriptor(secondDescriptor));
}

TEST_F(GraphicsTest, RejectsUnknownGraphicsPipelineEnumValues) {
    auto expectInvalid = [&](const NGraphics::GraphicsPipelineDescriptor& descriptor) {
        ExpectError(NCommon::EError::INVALID_ARGUMENT,
                    [&] { NGraphics::ValidateGraphicsPipelineDescriptor(descriptor); });
    };

    NGraphics::GraphicsPipelineDescriptor descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.Topology = static_cast<NGraphics::EPrimitiveTopology>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.VertexLayout.Bindings[0].InputRate = static_cast<NGraphics::EVertexInputRate>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.RasterState.PolygonMode = static_cast<NGraphics::EPolygonMode>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.RasterState.CullMode = static_cast<NGraphics::ECullMode>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.RasterState.FrontFace = static_cast<NGraphics::EFrontFace>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.DepthState.CompareOperation = static_cast<NGraphics::ECompareOperation>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.ColorBlendAttachments[0].SourceColorFactor = static_cast<NGraphics::EBlendFactor>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.ColorBlendAttachments[0].ColorOperation = static_cast<NGraphics::EBlendOperation>(0x7fffffff);
    expectInvalid(descriptor);

    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.Samples = static_cast<NGraphics::ESampleCount>(0x7fffffff);
    expectInvalid(descriptor);

    const auto invalidStageArtifact = PublishShaderArtifact(m_resources,
                                                            static_cast<NResources::EShaderStage>(0x7fffffff),
                                                            "invalid-stage",
                                                            {0x07230203U, 0x00010000U, 0U, 2U, 0U, 5U});
    descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    descriptor.Shaders[0] = NGraphics::Shader{m_resources, invalidStageArtifact};
    expectInvalid(descriptor);
}

TEST_F(GraphicsTest, RejectsInvalidGraphicsPipelineDescriptors) {
    NGraphics::GraphicsPipelineDescriptor colorPipelineWithoutFragment = MakeGraphicsPipelineDescriptor(m_resources);
    colorPipelineWithoutFragment.Shaders.pop_back();

    ExpectError(NCommon::EError::INVALID_ARGUMENT,
                [&] { NGraphics::ValidateGraphicsPipelineDescriptor(colorPipelineWithoutFragment); });

    NGraphics::GraphicsPipelineDescriptor invalidVertexLayout = MakeGraphicsPipelineDescriptor(m_resources);
    invalidVertexLayout.VertexLayout.Attributes[1].OffsetBytes = 16;

    ExpectError(NCommon::EError::INVALID_ARGUMENT,
                [&] { NGraphics::ValidateGraphicsPipelineDescriptor(invalidVertexLayout); });

    NGraphics::GraphicsPipelineDescriptor invalidBlendState = MakeGraphicsPipelineDescriptor(m_resources);
    invalidBlendState.ColorBlendAttachments.clear();

    ExpectError(NCommon::EError::INVALID_ARGUMENT,
                [&] { NGraphics::ValidateGraphicsPipelineDescriptor(invalidBlendState); });

    NGraphics::GraphicsPipelineDescriptor invalidDepthState = MakeGraphicsPipelineDescriptor(m_resources);
    invalidDepthState.DepthState.TestEnabled = true;

    ExpectError(NCommon::EError::INVALID_ARGUMENT,
                [&] { NGraphics::ValidateGraphicsPipelineDescriptor(invalidDepthState); });

    NGraphics::GraphicsPipelineDescriptor invalidShader = MakeGraphicsPipelineDescriptor(m_resources);
    const auto invalidArtifact =
            PublishShaderArtifact(m_resources, NResources::EShaderStage::VERTEX, "invalid", {1U, 2U, 3U});
    invalidShader.Shaders[0] = NGraphics::Shader{m_resources, invalidArtifact};

    ExpectError(NCommon::EError::INVALID_ARGUMENT,
                [&] { NGraphics::ValidateGraphicsPipelineDescriptor(invalidShader); });
}

TEST_F(GraphicsTest, CreatesGraphicsPipelineAndPreservesDescriptor) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::GraphicsPipelineDescriptor descriptor = MakeGraphicsPipelineDescriptor(m_resources);

    const NGraphics::GraphicsPipelineHandle pipeline = graphics.CreateGraphicsPipeline(descriptor);

    ASSERT_TRUE(pipeline.IsValid());
    ASSERT_EQ(m_state.CreatedGraphicsPipelines.size(), 1U);
    EXPECT_EQ(m_state.CreatedGraphicsPipelines[0], descriptor);
    EXPECT_EQ(graphics.GetGraphicsPipelineDescriptor(pipeline), descriptor);
}

TEST_F(GraphicsTest, DestroysGraphicsPipelineAfterCompletionPoint) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::GraphicsPipelineHandle pipeline =
            graphics.CreateGraphicsPipeline(MakeGraphicsPipelineDescriptor(m_resources));
    const NGraphics::CompletionPoint completion = graphics.SubmitFrame({
            .FrameIndex = 11,
            .RequiresPresentation = false,
            .ResourceUseRecords = {},
    });

    graphics.DestroyGraphicsPipeline(pipeline, completion);

    ASSERT_EQ(m_state.DestroyedGraphicsPipelines.size(), 1U);
    EXPECT_EQ(m_state.DestroyedGraphicsPipelines[0].first, pipeline.GetValue());
    ASSERT_TRUE(m_state.DestroyedGraphicsPipelines[0].second.has_value());
    EXPECT_EQ(*m_state.DestroyedGraphicsPipelines[0].second, completion.GetValue());
}

TEST_F(GraphicsTest, RejectsForeignAndStaleGraphicsPipelineHandles) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::GraphicsPipelineHandle pipeline =
            graphics.CreateGraphicsPipeline(MakeGraphicsPipelineDescriptor(m_resources));

    FakeGraphicsState otherState;
    g_fakeGraphicsState = &otherState;
    NGraphics::Graphics other = CreateGraphics();
    g_fakeGraphicsState = &m_state;

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { other.DestroyGraphicsPipeline(pipeline); });

    graphics.DestroyGraphicsPipeline(pipeline);

    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)graphics.GetGraphicsPipelineDescriptor(pipeline); });
}

TEST_F(GraphicsTest, RejectsDuplicateBackendPipelineWithoutDestroyingRegisteredObject) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::GraphicsPipelineHandle first =
            graphics.CreateGraphicsPipeline(MakeGraphicsPipelineDescriptor(m_resources));

    m_state.NextGraphicsPipeline = first.GetValue();

    ExpectError(NCommon::EError::INVALID_STATE,
                [&] { (void)graphics.CreateGraphicsPipeline(MakeGraphicsPipelineDescriptor(m_resources)); });

    EXPECT_TRUE(m_state.DestroyedGraphicsPipelines.empty());
    EXPECT_EQ(graphics.GetGraphicsPipelineDescriptor(first), MakeGraphicsPipelineDescriptor(m_resources));

    graphics.DestroyGraphicsPipeline(first);
    ASSERT_EQ(m_state.DestroyedGraphicsPipelines.size(), 1U);
    EXPECT_EQ(m_state.DestroyedGraphicsPipelines[0].first, first.GetValue());
    EXPECT_FALSE(m_state.DestroyedGraphicsPipelines[0].second.has_value());
}

TEST_F(GraphicsTest, RejectsForeignCompletionForDeferredGraphicsPipelineDestruction) {
    NGraphics::Graphics graphics = CreateGraphics();
    const NGraphics::GraphicsPipelineHandle pipeline =
            graphics.CreateGraphicsPipeline(MakeGraphicsPipelineDescriptor(m_resources));

    FakeGraphicsState otherState;
    g_fakeGraphicsState = &otherState;
    NGraphics::Graphics other = CreateGraphics();
    g_fakeGraphicsState = &m_state;

    const NGraphics::CompletionPoint otherCompletion = other.SubmitFrame({
            .FrameIndex = 1,
            .RequiresPresentation = false,
            .ResourceUseRecords = {},
    });

    ExpectError(NCommon::EError::INVALID_ARGUMENT,
                [&] { graphics.DestroyGraphicsPipeline(pipeline, otherCompletion); });
    EXPECT_EQ(m_state.DestroyedGraphicsPipelines.size(), 0U);
}

TEST_F(GraphicsTest, MaterialLayoutParticipatesInPipelineKeyAndIsValidated) {
    auto descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    const NGraphics::PipelineKey empty{descriptor};
    descriptor.MaterialBindings = {{0,
                                    NGraphics::EMaterialBindingType::CombinedImageSampler,
                                    NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Fragment)}};
    const NGraphics::PipelineKey textured{descriptor};
    EXPECT_NE(empty, textured);
    EXPECT_NE(empty.GetHash(), textured.GetHash());
    const auto original = descriptor;
    const auto changed = [&](auto change) {
        auto variant = original;
        change(variant.MaterialBindings.front());
        const NGraphics::PipelineKey key{variant};
        EXPECT_NE(textured, key);
        EXPECT_NE(textured.GetHash(), key.GetHash());
    };
    changed([](auto& binding) { binding.Binding = 1; });
    changed([](auto& binding) { binding.Type = NGraphics::EMaterialBindingType::SampledImage; });
    changed([](auto& binding) {
        binding.Visibility = NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Vertex);
    });
    descriptor.MaterialBindings.push_back(descriptor.MaterialBindings.front());
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { const NGraphics::PipelineKey key{descriptor}; });
    for (auto invalid:
         {NGraphics::MaterialBindingLayoutEntry{0, NGraphics::EMaterialBindingType::Sampler, 0},
          NGraphics::MaterialBindingLayoutEntry{0,
                                                NGraphics::EMaterialBindingType::Sampler,
                                                NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Compute)},
          NGraphics::MaterialBindingLayoutEntry{0,
                                                NGraphics::EMaterialBindingType::Sampler,
                                                NGraphics::ShaderVisibility(NGraphics::EShaderVisibility::Fragment),
                                                2}}) {
        descriptor.MaterialBindings = {invalid};
        ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { const NGraphics::PipelineKey key{descriptor}; });
    }
}

TEST_F(GraphicsTest, VertexPushConstantRangeParticipatesInPipelineKey) {
    auto descriptor = MakeGraphicsPipelineDescriptor(m_resources);
    const NGraphics::PipelineKey original{descriptor};
    descriptor.VertexPushConstantBytes = 64;
    const NGraphics::PipelineKey transformed{descriptor};
    EXPECT_NE(original, transformed);
    EXPECT_NE(original.GetHash(), transformed.GetHash());
    descriptor.VertexPushConstantBytes = 129;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { NGraphics::ValidateGraphicsPipelineDescriptor(descriptor); });
    descriptor.VertexPushConstantBytes = 3;
    ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { NGraphics::ValidateGraphicsPipelineDescriptor(descriptor); });
}

} // namespace

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

#include <graphics/vulkan/compute_scope.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>

namespace {

using NVulkan::EVulkanResourceUsage;

VkCommandBuffer Commands() {
    return reinterpret_cast<VkCommandBuffer>(std::uintptr_t{1});
}
VkPipeline Pipeline() {
    return reinterpret_cast<VkPipeline>(std::uintptr_t{2});
}
VkPipelineLayout Layout() {
    return reinterpret_cast<VkPipelineLayout>(std::uintptr_t{3});
}
VkDescriptorSet Set() {
    return reinterpret_cast<VkDescriptorSet>(std::uintptr_t{4});
}
VkDescriptorSetLayout SetLayout() {
    return reinterpret_cast<VkDescriptorSetLayout>(std::uintptr_t{7});
}
VkBuffer Buffer() {
    return reinterpret_cast<VkBuffer>(std::uintptr_t{5});
}
VkImage Image() {
    return reinterpret_cast<VkImage>(std::uintptr_t{6});
}
VkImageSubresourceRange ColorRange() {
    return {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
}
NGraphics::GraphicsShaderComputeCapabilities Limits() {
    return {.Compute = true,
            .MaxComputeWorkGroupCountX = 8,
            .MaxComputeWorkGroupCountY = 4,
            .MaxComputeWorkGroupCountZ = 2};
}

NVulkan::VulkanComputeDomain Domain() {
    return {.Device = reinterpret_cast<VkDevice>(std::uintptr_t{8}), .Epoch = 1, .QueueFamily = 0};
}
NVulkan::VulkanComputeLease Lease() {
    return {.Domain = Domain(),
            .LiveGeneration = std::make_shared<std::atomic_uint64_t>(1),
            .Generation = 1,
            .Owner = std::make_shared<int>(0)};
}
NVulkan::VulkanResolvedComputePipeline ResolvedPipeline(std::span<const NVulkan::VulkanComputeSetLayout> layouts = {}) {
    return {.Pipeline = Pipeline(), .Layout = Layout(), .RequiredSets = layouts, .Lease = Lease()};
}

void BindStorage(NVulkan::VulkanComputeScope& scope, bool includeImage = false) {
    const std::array slots{NVulkan::VulkanComputeBindingSlot{0}, NVulkan::VulkanComputeBindingSlot{1, true}};
    const std::array layouts{
            NVulkan::VulkanComputeSetLayout{SetLayout(), std::span{slots}.first(includeImage ? 2 : 1)}};
    const std::array buffers{
            NVulkan::VulkanComputeBufferBinding{.Binding = 0,
                                                .Buffer = Buffer(),
                                                .Offset = 0,
                                                .Size = 64,
                                                .Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE,
                                                .Lease = Lease()}};
    const std::array images{
            NVulkan::VulkanComputeImageBinding{.Binding = 1,
                                               .Image = Image(),
                                               .Range = ColorRange(),
                                               .Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE,
                                               .Lease = Lease()}};
    scope.BindPipeline(ResolvedPipeline(layouts));
    scope.BindDescriptorSet(0,
                            {.Set = Set(),
                             .Layout = SetLayout(),
                             .Buffers = buffers,
                             .Images = includeImage ? std::span<const NVulkan::VulkanComputeImageBinding>{images}
                                                    : std::span<const NVulkan::VulkanComputeImageBinding>{},
                             .Lease = Lease()});
}

class ComputeScopeTest: public testing::Test {
protected:
    void SetUp() override {
        OriginalBindPipeline = vkCmdBindPipeline;
        OriginalBindSets = vkCmdBindDescriptorSets;
        OriginalDispatch = vkCmdDispatch;
        OriginalBarrier = vkCmdPipelineBarrier2;
        vkCmdBindPipeline = BindPipeline;
        vkCmdBindDescriptorSets = BindSets;
        vkCmdDispatch = Dispatch;
        vkCmdPipelineBarrier2 = Barrier;
        Dispatches = 0;
        Binds = 0;
        Barriers = 0;
        LastBufferBarrier = {};
        LastImageBarrier = {};
    }
    void TearDown() override {
        vkCmdBindPipeline = OriginalBindPipeline;
        vkCmdBindDescriptorSets = OriginalBindSets;
        vkCmdDispatch = OriginalDispatch;
        vkCmdPipelineBarrier2 = OriginalBarrier;
    }
    static VKAPI_ATTR void VKAPI_CALL BindPipeline(VkCommandBuffer, VkPipelineBindPoint point, VkPipeline) {
        EXPECT_EQ(point, VK_PIPELINE_BIND_POINT_COMPUTE);
        ++Binds;
    }
    static VKAPI_ATTR void VKAPI_CALL BindSets(VkCommandBuffer,
                                               VkPipelineBindPoint point,
                                               VkPipelineLayout,
                                               std::uint32_t,
                                               std::uint32_t,
                                               const VkDescriptorSet*,
                                               std::uint32_t,
                                               const std::uint32_t*) {
        EXPECT_EQ(point, VK_PIPELINE_BIND_POINT_COMPUTE);
        ++Binds;
    }
    static VKAPI_ATTR void VKAPI_CALL Dispatch(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t) {
        ++Dispatches;
    }
    static VKAPI_ATTR void VKAPI_CALL Barrier(VkCommandBuffer, const VkDependencyInfo* dependency) {
        ++Barriers;
        if (dependency->bufferMemoryBarrierCount != 0) {
            LastBufferBarrier = dependency->pBufferMemoryBarriers[0];
        }
        if (dependency->imageMemoryBarrierCount != 0) {
            LastImageBarrier = dependency->pImageMemoryBarriers[0];
        }
    }

    inline static std::atomic<int> Dispatches = 0;
    inline static std::atomic<int> Binds = 0;
    inline static std::atomic<int> Barriers = 0;
    inline static VkBufferMemoryBarrier2 LastBufferBarrier{};
    inline static VkImageMemoryBarrier2 LastImageBarrier{};
    PFN_vkCmdBindPipeline OriginalBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets OriginalBindSets = nullptr;
    PFN_vkCmdDispatch OriginalDispatch = nullptr;
    PFN_vkCmdPipelineBarrier2 OriginalBarrier = nullptr;
};

TEST_F(ComputeScopeTest, RequiresComputeSupportAndValidGroupLimits) {
    NVulkan::VulkanResourceStateTracker states;
    auto limits = Limits();
    EXPECT_THROW((NVulkan::VulkanComputeRecording{VK_NULL_HANDLE, Domain(), limits, states}), NCommon::Exception);
    limits.Compute = false;
    {
        NVulkan::VulkanComputeRecording recording{Commands(), Domain(), limits, states};
        EXPECT_THROW((NVulkan::VulkanComputeScope{recording}), NCommon::Exception);
    }
    limits = Limits();
    limits.MaxComputeWorkGroupCountX = 0;
    {
        NVulkan::VulkanComputeRecording recording{Commands(), Domain(), limits, states};
        EXPECT_THROW((NVulkan::VulkanComputeScope{recording}), NCommon::Exception);
    }
    EXPECT_EQ(Dispatches, 0);
}

TEST_F(ComputeScopeTest, RejectsInvalidDispatchAndClosedScope) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
    NVulkan::VulkanComputeScope scope{recording};
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    EXPECT_THROW(scope.BindDescriptorSet(0, {.Set = Set(), .Layout = SetLayout()}), NCommon::Exception);
    auto invalidPipeline = ResolvedPipeline();
    invalidPipeline.Pipeline = VK_NULL_HANDLE;
    EXPECT_THROW(scope.BindPipeline(invalidPipeline), NCommon::Exception);
    scope.BindPipeline(ResolvedPipeline());
    EXPECT_THROW(scope.BindDescriptorSet(0, {.Set = Set(), .Layout = SetLayout()}), NCommon::Exception);
    for (const std::array invalid: {std::array{0U, 1U, 1U},
                                    std::array{1U, 0U, 1U},
                                    std::array{1U, 1U, 0U},
                                    std::array{9U, 1U, 1U},
                                    std::array{1U, 5U, 1U},
                                    std::array{1U, 1U, 3U},
                                    std::array{std::numeric_limits<std::uint32_t>::max(), 1U, 1U}}) {
        EXPECT_THROW(scope.Dispatch(invalid[0], invalid[1], invalid[2]), NCommon::Exception);
    }
    EXPECT_EQ(Dispatches, 0);
    scope.Dispatch(8, 4, 2);
    scope.End();
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    EXPECT_THROW(scope.End(), NCommon::Exception);
    EXPECT_EQ(Dispatches, 1);
    EXPECT_EQ(Binds, 1);
}

TEST_F(ComputeScopeTest, StorageHazardsTransitionToGraphicsAndRollbackOnFailure) {
    NVulkan::VulkanResourceStateTracker states;
    states.ImportBuffer(Buffer(), 0, 64, NVulkan::MakeVulkanBufferState(EVulkanResourceUsage::TransferWrite));
    NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
    {
        NVulkan::VulkanComputeScope scope{recording};
        BindStorage(scope, true);
        scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
        scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
        scope.Dispatch(1, 1, 1);
        scope.End();
        EXPECT_FALSE(states.GetImageState(Image(), ColorRange()).has_value());
    }
    EXPECT_EQ(LastImageBarrier.newLayout, VK_IMAGE_LAYOUT_GENERAL);
    EXPECT_EQ(LastImageBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(LastBufferBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const auto imageBarrier =
            recording.States().TransitionImage({Image(), EVulkanResourceUsage::GraphicsSampledRead, ColorRange()});
    ASSERT_TRUE(imageBarrier.has_value());
    EXPECT_EQ(imageBarrier->srcStageMask, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    EXPECT_EQ(imageBarrier->srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(imageBarrier->newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto bufferBarrier = recording.States().TransitionBuffer({Buffer(), 0, 64, EVulkanResourceUsage::VertexRead});
    ASSERT_TRUE(bufferBarrier.has_value());
    EXPECT_EQ(bufferBarrier->srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(bufferBarrier->dstAccessMask, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    {
        NVulkan::VulkanComputeScope scope{recording};
        BindStorage(scope, true);
        scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::COMPUTE_STORAGE_READ_WRITE);
        EXPECT_THROW(scope.UseBuffer(Buffer(), 0, 0, EVulkanResourceUsage::COMPUTE_STORAGE_READ), NCommon::Exception);
    }
    EXPECT_THROW((void)recording.ResourceUses(), NCommon::Exception);
    EXPECT_FALSE(states.GetImageState(Image(), ColorRange()).has_value());
}

TEST_F(ComputeScopeTest, RejectsNonStorageUsageAndOverflowingRanges) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
    NVulkan::VulkanComputeScope scope{recording};
    EXPECT_THROW(scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::VertexRead), NCommon::Exception);
    EXPECT_THROW(scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::ShaderSampledRead), NCommon::Exception);
    EXPECT_THROW(scope.UseBuffer(Buffer(),
                                 10,
                                 std::numeric_limits<VkDeviceSize>::max() - 1,
                                 EVulkanResourceUsage::COMPUTE_STORAGE_READ),
                 NCommon::Exception);
    EXPECT_EQ(Barriers, 0);
}

TEST_F(ComputeScopeTest, RequiresMatchingDescriptorSetsAndResources) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
    NVulkan::VulkanComputeScope scope{recording};
    const std::array slots{NVulkan::VulkanComputeBindingSlot{0}};
    const std::array layouts{NVulkan::VulkanComputeSetLayout{SetLayout(), slots}};
    scope.BindPipeline(ResolvedPipeline(layouts));
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    EXPECT_THROW(scope.BindDescriptorSet(0, {.Set = Set(), .Layout = VK_NULL_HANDLE}), NCommon::Exception);
    EXPECT_THROW(scope.BindDescriptorSet(1, {.Set = Set(), .Layout = SetLayout()}), NCommon::Exception);
    const std::array buffers{NVulkan::VulkanComputeBufferBinding{.Binding = 0,
                                                                 .Buffer = Buffer(),
                                                                 .Offset = 0,
                                                                 .Size = 64,
                                                                 .Access = EVulkanResourceUsage::COMPUTE_STORAGE_READ,
                                                                 .Lease = Lease()}};
    EXPECT_THROW(scope.BindDescriptorSet(0, {.Set = Set(), .Layout = SetLayout(), .Lease = Lease()}),
                 NCommon::Exception);
    scope.BindDescriptorSet(0, {.Set = Set(), .Layout = SetLayout(), .Buffers = buffers, .Lease = Lease()});
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    EXPECT_THROW(scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_WRITE), NCommon::Exception);
    EXPECT_THROW(scope.UseBuffer(Buffer(), 32, 32, EVulkanResourceUsage::COMPUTE_STORAGE_READ), NCommon::Exception);
    EXPECT_THROW(scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::COMPUTE_STORAGE_READ), NCommon::Exception);
    scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_READ);
    scope.Dispatch(1, 1, 1);
    scope.BindPipeline(ResolvedPipeline(layouts));
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    scope.End();
}

TEST_F(ComputeScopeTest, ReappliesDeclaredAccessAtEveryDispatch) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
    NVulkan::VulkanComputeScope scope{recording};
    BindStorage(scope);
    scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
    scope.Dispatch(1, 1, 1);
    EXPECT_EQ(Barriers, 0);
    scope.Dispatch(1, 1, 1);
    EXPECT_EQ(Barriers, 1);
    EXPECT_EQ(LastBufferBarrier.srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(LastBufferBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_READ);
    scope.Dispatch(1, 1, 1);
    EXPECT_EQ(Barriers, 2);
    EXPECT_EQ(LastBufferBarrier.srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(LastBufferBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    scope.Dispatch(1, 1, 1);
    EXPECT_EQ(Barriers, 3);
    EXPECT_NE(LastBufferBarrier.srcAccessMask & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 0U);
    scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
    scope.Dispatch(1, 1, 1);
    EXPECT_EQ(Barriers, 4);
    EXPECT_EQ(LastBufferBarrier.srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    EXPECT_EQ(LastBufferBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    scope.End();
}

TEST_F(ComputeScopeTest, FatalTransitionFailureCannotCommit) {
    NVulkan::VulkanResourceStateTracker states;
    states.ImportBuffer(Buffer(), 0, 32, NVulkan::MakeVulkanBufferState(EVulkanResourceUsage::TransferRead));
    {
        NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
        NVulkan::VulkanComputeScope scope{recording};
        BindStorage(scope);
        scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
        EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
        EXPECT_THROW(scope.End(), NCommon::Exception);
        EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    }
    EXPECT_EQ(Dispatches, 0);
    const auto state = states.GetBufferState(Buffer(), 0, 32);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->AccessMask, VK_ACCESS_2_TRANSFER_READ_BIT);
}

TEST_F(ComputeScopeTest, RejectsForeignDeviceQueueAndStaleGenerationBeforeRecording) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeRecording recording{Commands(), Domain(), Limits(), states};
    EXPECT_THROW((NVulkan::VulkanComputeRecording{Commands(), Domain(), Limits(), states}), NCommon::Exception);
    NVulkan::VulkanComputeScope scope{recording};
    EXPECT_THROW((NVulkan::VulkanComputeScope{recording}), NCommon::Exception);
    std::thread foreignLane{[&scope] { EXPECT_THROW(scope.BindPipeline(ResolvedPipeline()), NCommon::Exception); }};
    foreignLane.join();
    auto pipeline = ResolvedPipeline();
    pipeline.Lease.Domain.Device = reinterpret_cast<VkDevice>(std::uintptr_t{9});
    EXPECT_THROW(scope.BindPipeline(pipeline), NCommon::Exception);
    pipeline.Lease.Domain = Domain();
    ++pipeline.Lease.Domain.QueueFamily;
    EXPECT_THROW(scope.BindPipeline(pipeline), NCommon::Exception);
    pipeline.Lease.Domain = Domain();
    ++pipeline.Lease.Domain.Epoch;
    EXPECT_THROW(scope.BindPipeline(pipeline), NCommon::Exception);
    pipeline.Lease.Domain = Domain();
    const auto generation = std::make_shared<std::atomic_uint64_t>(1);
    pipeline.Lease.LiveGeneration = generation;
    scope.BindPipeline(pipeline);
    generation->store(2);
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    pipeline.Lease.Generation = 2;
    scope.BindPipeline(pipeline);
    scope.Dispatch(1, 1, 1);
    scope.End();
    EXPECT_EQ(Binds, 2);
    EXPECT_EQ(Dispatches, 1);
}

TEST_F(ComputeScopeTest, SeparateTrackersSupportOneOrEightWorkers) {
    for (const int workerCount: {1, 8}) {
        Dispatches = 0;
        std::vector<std::thread> workers;
        workers.reserve(workerCount);
        for (int i = 0; i < workerCount; ++i) {
            workers.emplace_back([i] {
                NVulkan::VulkanResourceStateTracker states;
                const auto commands = reinterpret_cast<VkCommandBuffer>(static_cast<std::uintptr_t>(i + 1));
                NVulkan::VulkanComputeRecording recording{commands, Domain(), Limits(), states};
                NVulkan::VulkanComputeScope scope{recording};
                scope.BindPipeline(ResolvedPipeline());
                scope.Dispatch(1, 1, 1);
                scope.End();
            });
        }
        for (auto& worker: workers) {
            worker.join();
        }
        EXPECT_EQ(Dispatches, workerCount);
    }
}

} // namespace

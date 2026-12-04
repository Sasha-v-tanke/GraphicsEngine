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
    EXPECT_THROW((NVulkan::VulkanComputeScope{VK_NULL_HANDLE, limits, states}), NCommon::Exception);
    limits.Compute = false;
    EXPECT_THROW((NVulkan::VulkanComputeScope{Commands(), limits, states}), NCommon::Exception);
    limits = Limits();
    limits.MaxComputeWorkGroupCountX = 0;
    EXPECT_THROW((NVulkan::VulkanComputeScope{Commands(), limits, states}), NCommon::Exception);
    EXPECT_EQ(Dispatches, 0);
}

TEST_F(ComputeScopeTest, RejectsInvalidDispatchAndClosedScope) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeScope scope{Commands(), Limits(), states};
    EXPECT_THROW(scope.Dispatch(1, 1, 1), NCommon::Exception);
    EXPECT_THROW(scope.BindDescriptorSet(0, Set()), NCommon::Exception);
    EXPECT_THROW(scope.BindPipeline(VK_NULL_HANDLE, Layout()), NCommon::Exception);
    scope.BindPipeline(Pipeline(), Layout());
    scope.BindDescriptorSet(0, Set());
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
    EXPECT_EQ(Binds, 2);
}

TEST_F(ComputeScopeTest, StorageHazardsTransitionToGraphicsAndRollbackOnFailure) {
    NVulkan::VulkanResourceStateTracker states;
    states.ImportBuffer(Buffer(), 0, 64, NVulkan::MakeVulkanBufferState(EVulkanResourceUsage::TransferWrite));
    {
        NVulkan::VulkanComputeScope scope{Commands(), Limits(), states};
        scope.BindPipeline(Pipeline(), Layout());
        scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::ComputeStorageWrite);
        scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::ComputeStorageWrite);
        scope.Dispatch(1, 1, 1);
        scope.End();
    }
    EXPECT_EQ(LastImageBarrier.newLayout, VK_IMAGE_LAYOUT_GENERAL);
    EXPECT_EQ(LastImageBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(LastBufferBarrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const auto imageBarrier =
            states.TransitionImage({Image(), EVulkanResourceUsage::GraphicsSampledRead, ColorRange()});
    ASSERT_TRUE(imageBarrier.has_value());
    EXPECT_EQ(imageBarrier->srcStageMask, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    EXPECT_EQ(imageBarrier->srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(imageBarrier->newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto bufferBarrier = states.TransitionBuffer({Buffer(), 0, 64, EVulkanResourceUsage::VertexRead});
    ASSERT_TRUE(bufferBarrier.has_value());
    EXPECT_EQ(bufferBarrier->srcAccessMask, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    EXPECT_EQ(bufferBarrier->dstAccessMask, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    {
        NVulkan::VulkanComputeScope scope{Commands(), Limits(), states};
        scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::ComputeStorageReadWrite);
        EXPECT_THROW(scope.UseBuffer(Buffer(), 0, 0, EVulkanResourceUsage::ComputeStorageRead), NCommon::Exception);
    }
    const auto state = states.GetImageState(Image(), ColorRange());
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->Layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

TEST_F(ComputeScopeTest, RejectsNonStorageUsageAndOverflowingRanges) {
    NVulkan::VulkanResourceStateTracker states;
    NVulkan::VulkanComputeScope scope{Commands(), Limits(), states};
    EXPECT_THROW(scope.UseBuffer(Buffer(), 0, 64, EVulkanResourceUsage::VertexRead), NCommon::Exception);
    EXPECT_THROW(scope.UseImage(Image(), ColorRange(), EVulkanResourceUsage::ShaderSampledRead), NCommon::Exception);
    EXPECT_THROW(scope.UseBuffer(Buffer(),
                                 10,
                                 std::numeric_limits<VkDeviceSize>::max() - 1,
                                 EVulkanResourceUsage::ComputeStorageRead),
                 NCommon::Exception);
    EXPECT_EQ(Barriers, 0);
}

TEST_F(ComputeScopeTest, SeparateTrackersSupportOneOrEightWorkers) {
    for (const int workerCount: {1, 8}) {
        Dispatches = 0;
        std::vector<std::thread> workers;
        workers.reserve(workerCount);
        for (int i = 0; i < workerCount; ++i) {
            workers.emplace_back([] {
                NVulkan::VulkanResourceStateTracker states;
                NVulkan::VulkanComputeScope scope{Commands(), Limits(), states};
                scope.BindPipeline(Pipeline(), Layout());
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

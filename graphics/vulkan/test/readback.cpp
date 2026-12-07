#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>
#include <vulkan.h>

#include <graphics/vulkan/frame_context.h>
#include <graphics/vulkan/instance.h>
#include <graphics/vulkan/readback_manager.h>
#include <graphics/vulkan/upload_manager.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>

namespace {

constexpr std::uint64_t WAIT_TIMEOUT_NS = 10'000'000'000;
constexpr std::array PATTERN{
        std::byte{0x01},
        std::byte{0x12},
        std::byte{0x23},
        std::byte{0x34},
        std::byte{0x45},
        std::byte{0x56},
        std::byte{0x67},
        std::byte{0x78},
        std::byte{0x89},
        std::byte{0x9A},
        std::byte{0xAB},
        std::byte{0xBC},
        std::byte{0xCD},
        std::byte{0xDE},
        std::byte{0xEF},
        std::byte{0xFF},
};

class TimelineGate {
public:
    explicit TimelineGate(VkDevice device)
        : m_device(device) {
        const VkSemaphoreTypeCreateInfo timeline{
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                .pNext = nullptr,
                .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                .initialValue = 0,
        };
        const VkSemaphoreCreateInfo info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                         .pNext = &timeline,
                                         .flags = 0};
        EXPECT_EQ(vkCreateSemaphore(device, &info, nullptr, &m_handle), VK_SUCCESS);
    }

    ~TimelineGate() {
        vkDestroySemaphore(m_device, m_handle, nullptr);
    }

    [[nodiscard]] VkSemaphoreSubmitInfo WaitInfo(std::uint64_t value) const {
        return {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                .pNext = nullptr,
                .semaphore = m_handle,
                .value = value,
                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .deviceIndex = 0};
    }

    void Signal(std::uint64_t value) {
        if (value > m_signalled) {
            const VkSemaphoreSignalInfo info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                             .pNext = nullptr,
                                             .semaphore = m_handle,
                                             .value = value};
            EXPECT_EQ(vkSignalSemaphore(m_device, &info), VK_SUCCESS);
            m_signalled = value;
        }
    }

private:
    VkDevice m_device;
    VkSemaphore m_handle = VK_NULL_HANDLE;
    std::uint64_t m_signalled = 0;
};

class GateRelease {
public:
    explicit GateRelease(TimelineGate& gate)
        : m_gate(gate) {
    }

    ~GateRelease() {
        m_gate.Signal(2);
    }

private:
    TimelineGate& m_gate;
};

class ScopedReadbackFaults {
public:
    ScopedReadbackFaults() {
        m_submit = std::exchange(vkQueueSubmit2, Submit);
        m_counter = std::exchange(vkGetSemaphoreCounterValue, Counter);
    }

    ~ScopedReadbackFaults() {
        vkQueueSubmit2 = m_submit;
        vkGetSemaphoreCounterValue = m_counter;
        SubmitResult = VK_SUCCESS;
        CounterResult = VK_SUCCESS;
    }

    inline static VkResult SubmitResult = VK_SUCCESS;
    inline static VkResult CounterResult = VK_SUCCESS;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue,
                                                 std::uint32_t count,
                                                 const VkSubmitInfo2* submissions,
                                                 VkFence fence) {
        const VkResult result = std::exchange(SubmitResult, VK_SUCCESS);
        return result == VK_SUCCESS ? m_submit(queue, count, submissions, fence) : result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Counter(VkDevice device, VkSemaphore semaphore, std::uint64_t* value) {
        const VkResult result = std::exchange(CounterResult, VK_SUCCESS);
        return result == VK_SUCCESS ? m_counter(device, semaphore, value) : result;
    }

private:
    inline static PFN_vkQueueSubmit2 m_submit = nullptr;
    inline static PFN_vkGetSemaphoreCounterValue m_counter = nullptr;
};

class VulkanReadback: public testing::Test {
protected:
    void SetUp() override {
        const bool required = std::getenv("GRAPHICS_ENGINE_REQUIRE_COMPUTE_VULKAN") != nullptr;
        try {
            m_instance = std::make_unique<NVulkan::VulkanInstance>(NVulkan::VulkanInstanceConfig{
                    .RequiredExtensions = {VK_KHR_SURFACE_EXTENSION_NAME},
                    .OptionalExtensions = {},
                    .ValidationMode = required ? NVulkan::EValidationMode::Required
                                               : NVulkan::EValidationMode::EnabledIfAvailable,
                    .EnableDebugUtils = true,
                    .DebugMessageHandler =
                            [this](const NVulkan::VulkanDebugMessage& message) {
                                if ((message.Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
                                    ++m_errors;
                                    ADD_FAILURE() << message.Message;
                                }
                            },
            });
            if (required) {
                ASSERT_TRUE(m_instance->IsDebugUtilsEnabled() && m_instance->IsValidationEnabled());
            }

            std::uint32_t count = 0;
            ASSERT_EQ(vkEnumeratePhysicalDevices(m_instance->GetHandle(), &count, nullptr), VK_SUCCESS);
            if (count == 0) {
                ASSERT_FALSE(required) << "Vulkan device unavailable";
                GTEST_SKIP() << "Vulkan device unavailable";
            }
            std::vector<VkPhysicalDevice> candidates(count);
            ASSERT_EQ(vkEnumeratePhysicalDevices(m_instance->GetHandle(), &count, candidates.data()), VK_SUCCESS);
            for (VkPhysicalDevice candidate: candidates) {
                if (TryDevice(candidate)) {
                    m_allocator = std::make_unique<NVulkan::VulkanMemoryAllocator>(m_instance->GetHandle(),
                                                                                   candidate,
                                                                                   *m_device,
                                                                                   m_states);
                    return;
                }
            }
        } catch (const NCommon::Exception& error) {
            ASSERT_FALSE(required) << error.what();
            GTEST_SKIP() << error.what();
        }
        ASSERT_FALSE(required) << "Vulkan graphics timeline unavailable";
        GTEST_SKIP() << "Vulkan graphics timeline unavailable";
    }

    void TearDown() override {
        m_allocator.reset();
        m_device.reset();
        m_instance.reset();
        EXPECT_EQ(m_errors.load(), 0U);
    }

    [[nodiscard]] NVulkan::VulkanBufferAllocation MakeBuffer() {
        return NVulkan::CreateVulkanBuffer(
                *m_allocator,
                {.SizeBytes = PATTERN.size(),
                 .Usage = NGraphics::EBufferUsage::TransferSource | NGraphics::EBufferUsage::TransferDestination,
                 .Access = NGraphics::EBufferAccess::GpuRead | NGraphics::EBufferAccess::GpuWrite});
    }

    static void WaitThrough(NVulkan::VulkanSubmissionManager& submissions) {
        submissions.Wait(submissions.SubmitGraphics({}), WAIT_TIMEOUT_NS);
    }

protected:
    std::unique_ptr<NVulkan::VulkanInstance> m_instance;
    std::unique_ptr<NVulkan::VulkanDevice> m_device;
    NVulkan::VulkanResourceStateTracker m_states;
    std::unique_ptr<NVulkan::VulkanMemoryAllocator> m_allocator;

private:
    bool TryDevice(VkPhysicalDevice candidate) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(candidate, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_3) {
            return false;
        }

        VkPhysicalDeviceVulkan12Features features12{};
        features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceVulkan13Features features13{};
        features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        features13.pNext = &features12;
        VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                           .pNext = &features13,
                                           .features = {}};
        vkGetPhysicalDeviceFeatures2(candidate, &features);
        if (!features12.timelineSemaphore || !features13.synchronization2) {
            return false;
        }

        std::uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
        for (std::uint32_t index = 0; index < count; ++index) {
            if ((families[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
                continue;
            }
            NVulkan::VulkanPhysicalDeviceSelection selected{
                    .Handle = candidate,
                    .Capabilities = {},
                    .GraphicsQueueFamilyIndex = index,
                    .PresentQueueFamilyIndex = index,
            };
            selected.Capabilities.Features = {.TimelineSemaphore = true, .Synchronization2 = true};
            selected.Capabilities.QueueFamilies = {
                    {.Index = index, .QueueCount = families[index].queueCount, .Graphics = true},
            };
            std::uint32_t extensionCount = 0;
            if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr) != VK_SUCCESS) {
                return false;
            }
            std::vector<VkExtensionProperties> extensions(extensionCount);
            if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, extensions.data()) !=
                VK_SUCCESS) {
                return false;
            }
            for (const VkExtensionProperties& extension: extensions) {
                selected.Capabilities.Extensions.emplace_back(extension.extensionName);
            }
            m_device = std::make_unique<NVulkan::VulkanDevice>(selected);
            return true;
        }
        return false;
    }

private:
    std::atomic<unsigned> m_errors = 0;
};

TEST_F(VulkanReadback, ExactCompletionCancellationBudgetAndRecycle) {
    TimelineGate gate{m_device->GetHandle()};
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanUploadManager uploads{*m_device, *m_allocator, submissions, m_states};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, 24};
    NVulkan::VulkanFrameContextRing frames{*m_device, 2};
    GateRelease releaseGate{gate};
    NVulkan::VulkanBufferAllocation source = MakeBuffer();
    EXPECT_THROW((void)readbacks.ReadBuffer(source, {.SizeBytes = 0}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadBuffer(source,
                                            {.OffsetBytes = std::numeric_limits<std::uint64_t>::max(),
                                             .SizeBytes = std::numeric_limits<std::uint64_t>::max()}),
                 NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadBuffer(source, {.OffsetBytes = 15, .SizeBytes = 2}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadBuffer(source, {.SizeBytes = 1}), NCommon::Exception);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);

    (void)uploads.UploadBuffer(source, PATTERN);
    const std::weak_ptr<void> nativeLifetime = source.GetRetentionToken();
    ASSERT_NE(frames.TryAcquire({.FrameIndex = 0, .FrameSlotIndex = 0}, nullptr), nullptr);
    (void)submissions.SubmitGraphics(
            {.WaitSemaphores = {gate.WaitInfo(1)}, .CommandBuffers = {}, .SignalSemaphores = {}});
    std::shared_ptr<const int> firstResource = std::make_shared<const int>(1);
    const std::weak_ptr<const int> firstLifetime = firstResource;
    const NGraphics::ReadbackOperation first =
            readbacks.ReadBuffer(source, {.OffsetBytes = 1, .SizeBytes = 11}, {1, std::move(firstResource)});
    const NVulkan::VulkanQueueCompletion firstMarker = submissions.SubmitGraphics({});
    frames.MarkSubmitted({.FrameIndex = 0, .FrameSlotIndex = 0}, firstMarker.Value);
    ASSERT_NE(frames.TryAcquire({.FrameIndex = 1, .FrameSlotIndex = 1}, nullptr), nullptr);
    (void)submissions.SubmitGraphics(
            {.WaitSemaphores = {gate.WaitInfo(2)}, .CommandBuffers = {}, .SignalSemaphores = {}});
    std::shared_ptr<const int> secondResource = std::make_shared<const int>(2);
    const std::weak_ptr<const int> secondLifetime = secondResource;
    const NGraphics::ReadbackOperation cancelled =
            readbacks.ReadBuffer(source, {.OffsetBytes = 3, .SizeBytes = 13}, {2, std::move(secondResource)});
    const NVulkan::VulkanQueueCompletion secondMarker = submissions.SubmitGraphics({});
    frames.MarkSubmitted({.FrameIndex = 1, .FrameSlotIndex = 1}, secondMarker.Value);
    std::jthread worker([first, cancelled] {
        EXPECT_EQ(first.GetStatus(), NGraphics::EReadbackStatus::PENDING);
        EXPECT_TRUE(first.GetBytes().empty());
        EXPECT_TRUE(cancelled.Cancel());
    });
    worker.join();
    EXPECT_EQ(readbacks.GetPendingBytes(), 24U);
    EXPECT_THROW((void)readbacks.ReadBuffer(source, {.SizeBytes = 1}), NCommon::Exception);
    source = {};
    readbacks.Poll();
    ASSERT_FALSE(nativeLifetime.expired());
    ASSERT_FALSE(firstLifetime.expired());
    ASSERT_FALSE(secondLifetime.expired());

    gate.Signal(1);
    submissions.Wait(firstMarker, WAIT_TIMEOUT_NS);
    readbacks.Poll();
    EXPECT_EQ(first.GetStatus(), NGraphics::EReadbackStatus::READY);
    EXPECT_TRUE(std::ranges::equal(first.GetBytes(), std::span{PATTERN}.subspan(1, 11)));
    EXPECT_EQ(cancelled.GetStatus(), NGraphics::EReadbackStatus::CANCELLED);
    EXPECT_TRUE(cancelled.GetBytes().empty());
    EXPECT_EQ(readbacks.GetPendingBytes(), 13U);
    const auto isCompleted = [&submissions](std::uint64_t value) { return submissions.IsCompleted({.Value = value}); };
    EXPECT_NE(frames.TryAcquire({.FrameIndex = 2, .FrameSlotIndex = 0}, isCompleted), nullptr);
    EXPECT_EQ(frames.TryAcquire({.FrameIndex = 3, .FrameSlotIndex = 1}, isCompleted), nullptr);
    EXPECT_TRUE(firstLifetime.expired());
    EXPECT_FALSE(secondLifetime.expired());
    EXPECT_FALSE(nativeLifetime.expired());

    gate.Signal(2);
    submissions.Wait(secondMarker, WAIT_TIMEOUT_NS);
    readbacks.Poll();
    uploads.ReleaseCompleted();
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
    EXPECT_TRUE(secondLifetime.expired());
    EXPECT_TRUE(nativeLifetime.expired());
    EXPECT_TRUE(cancelled.GetBytes().empty());

    NVulkan::VulkanBufferAllocation replacement = MakeBuffer();
    std::array reversed = PATTERN;
    std::ranges::reverse(reversed);
    (void)uploads.UploadBuffer(replacement, reversed);
    for (int round = 0; round < 32; ++round) {
        const NGraphics::ReadbackOperation left = readbacks.ReadBuffer(replacement, {.SizeBytes = 8});
        const NGraphics::ReadbackOperation right =
                readbacks.ReadBuffer(replacement, {.OffsetBytes = 8, .SizeBytes = 8});
        WaitThrough(submissions);
        readbacks.Poll();
        EXPECT_TRUE(std::ranges::equal(left.GetBytes(), std::span{reversed}.first<8>()));
        EXPECT_TRUE(std::ranges::equal(right.GetBytes(), std::span{reversed}.last<8>()));
        EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
    }
    EXPECT_TRUE(std::ranges::equal(first.GetBytes(), std::span{PATTERN}.subspan(1, 11)));
}

TEST_F(VulkanReadback, CopiesOneMipAndArrayLayer) {
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanFrameContextRing frames{*m_device, 1};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, 24};
    NVulkan::VulkanImageAllocation image = NVulkan::CreateVulkanImage(
            *m_allocator,
            {.Extent = {.Width = 6, .Height = 4},
             .MipLevels = 2,
             .ArrayLayers = 2,
             .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::TransferSource,
             .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite)});
    EXPECT_THROW((void)readbacks.ReadImage(image, {.MipLevel = 2}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadImage(image, {.MipLevel = 1, .ArrayLayer = 2}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadImage(image, {.MipLevel = 1, .ArrayLayer = 1}), NCommon::Exception);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);

    NVulkan::VulkanFrameContext* frame = frames.TryAcquire({.FrameIndex = 0, .FrameSlotIndex = 0}, nullptr);
    ASSERT_NE(frame, nullptr);
    const VkCommandBufferAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                 .pNext = nullptr,
                                                 .commandPool = frame->GetCommandPool(),
                                                 .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                 .commandBufferCount = 1};
    VkCommandBuffer command = VK_NULL_HANDLE;
    ASSERT_EQ(vkAllocateCommandBuffers(m_device->GetHandle(), &allocation, &command), VK_SUCCESS);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    ASSERT_EQ(vkBeginCommandBuffer(command, &begin), VK_SUCCESS);
    const VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 1,
            .levelCount = 1,
            .baseArrayLayer = 1,
            .layerCount = 1,
    };
    const std::optional<VkImageMemoryBarrier2> barrier = m_states.TransitionImage({
            .Image = image.GetImage(),
            .Usage = NVulkan::EVulkanResourceUsage::TransferWrite,
            .SubresourceRange = range,
    });
    ASSERT_TRUE(barrier);
    NVulkan::RecordVulkanResourceBarrier(command, *barrier);
    const VkClearColorValue color{.float32 = {1.0F, 0.0F, 1.0F, 1.0F}};
    vkCmdClearColorImage(command, image.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    ASSERT_EQ(vkEndCommandBuffer(command), VK_SUCCESS);
    const NVulkan::VulkanQueueCompletion fill = submissions.SubmitGraphics({
            .WaitSemaphores = {},
            .CommandBuffers = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                .pNext = nullptr,
                                .commandBuffer = command,
                                .deviceMask = 0}},
            .SignalSemaphores = {},
            .ResourceUses = {image.GetRetentionToken()},
    });
    frames.MarkSubmitted({.FrameIndex = 0, .FrameSlotIndex = 0}, fill.Value);

    const NGraphics::ReadbackOperation operation = readbacks.ReadImage(image, {.MipLevel = 1, .ArrayLayer = 1});
    EXPECT_THROW((void)readbacks.ReadImage(image, {.MipLevel = 1, .ArrayLayer = 0}), NCommon::Exception);
    WaitThrough(submissions);
    readbacks.Poll();
    EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::READY);
    ASSERT_EQ(operation.GetBytes().size(), 24U);
    const std::array pixel{std::byte{0xFF}, std::byte{0x00}, std::byte{0xFF}, std::byte{0xFF}};
    for (std::size_t offset = 0; offset < operation.GetBytes().size(); offset += pixel.size()) {
        EXPECT_TRUE(std::ranges::equal(operation.GetBytes().subspan(offset, pixel.size()), pixel));
    }
    VkImageSubresourceRange other = range;
    other.baseArrayLayer = 0;
    const std::optional<NVulkan::VulkanImageState> otherState = m_states.GetImageState(image.GetImage(), other);
    EXPECT_FALSE(otherState);
}

TEST_F(VulkanReadback, ManagerDestructionLeavesPendingNativeUsesRetiredByTheQueue) {
    TimelineGate gate{m_device->GetHandle()};
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanUploadManager uploads{*m_device, *m_allocator, submissions, m_states};
    GateRelease releaseGate{gate};
    NVulkan::VulkanBufferAllocation source = MakeBuffer();
    (void)uploads.UploadBuffer(source, PATTERN);
    WaitThrough(submissions);
    uploads.ReleaseCompleted();

    const std::weak_ptr<void> nativeLifetime = source.GetRetentionToken();
    NGraphics::ReadbackOperation operation;
    (void)submissions.SubmitGraphics(
            {.WaitSemaphores = {gate.WaitInfo(1)}, .CommandBuffers = {}, .SignalSemaphores = {}});
    {
        NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions};
        operation = readbacks.ReadBuffer(source, {.SizeBytes = PATTERN.size()});
        source = {};
    }
    EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::CANCELLED);
    EXPECT_TRUE(operation.GetBytes().empty());
    EXPECT_FALSE(nativeLifetime.expired());

    gate.Signal(1);
    WaitThrough(submissions);
    submissions.ReleaseCompleted();
    EXPECT_TRUE(nativeLifetime.expired());
}

TEST_F(VulkanReadback, SubmitRollbackAndDeviceLossPublishNoBytes) {
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanUploadManager uploads{*m_device, *m_allocator, submissions, m_states};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, PATTERN.size()};
    NVulkan::VulkanBufferAllocation source = MakeBuffer();
    (void)uploads.UploadBuffer(source, PATTERN);
    WaitThrough(submissions);
    uploads.ReleaseCompleted();
    ScopedReadbackFaults faults;
    ScopedReadbackFaults::SubmitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    EXPECT_THROW((void)readbacks.ReadBuffer(source, {.SizeBytes = PATTERN.size()}), NCommon::Exception);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
    const std::optional<NVulkan::VulkanBufferState> state =
            m_states.GetBufferState(source.GetBuffer(), 0, PATTERN.size());
    ASSERT_TRUE(state);
    EXPECT_EQ(state->AccessMask, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    const NGraphics::ReadbackOperation lost = readbacks.ReadBuffer(source, {.SizeBytes = PATTERN.size()});
    WaitThrough(submissions);
    ScopedReadbackFaults::CounterResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    EXPECT_THROW(readbacks.Poll(), NCommon::Exception);
    EXPECT_EQ(lost.GetStatus(), NGraphics::EReadbackStatus::PENDING);
    EXPECT_TRUE(lost.GetBytes().empty());
    EXPECT_EQ(readbacks.GetPendingBytes(), PATTERN.size());

    // Inject loss only after the real queue is idle through the operation.
    ScopedReadbackFaults::CounterResult = VK_ERROR_DEVICE_LOST;
    readbacks.Poll();
    EXPECT_EQ(lost.GetStatus(), NGraphics::EReadbackStatus::DEVICE_LOST);
    EXPECT_TRUE(lost.GetBytes().empty());
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
    EXPECT_THROW((void)readbacks.ReadBuffer(source, {.SizeBytes = PATTERN.size()}), NCommon::Exception);
}

} // namespace

#include "external/vma/detail/vma_config.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// clang-format off
#include <vulkan.h>
#include <vk_mem_alloc.h>
// clang-format on

#include <graphics/backend/factory.h>
#include <graphics/memory_budget.h>
#include <graphics/presentation.h>
#include <graphics/vulkan/frame_context.h>
#include <graphics/vulkan/instance.h>
#include <graphics/vulkan/presentation_access.h>
#include <graphics/vulkan/readback_manager.h>
#include <graphics/vulkan/upload_manager.h>
#include <gtest/gtest.h>
#include <lib/common/error/error.h>
#include <lib/common/error/exception.h>
#include <tests/common/test_error.h>
#include <window/window.h>
#include <window/window_runtime.h>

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
        m_properties = std::exchange(vkGetPhysicalDeviceProperties2, Properties);
        m_allocateCommands = std::exchange(vkAllocateCommandBuffers, AllocateCommands);
    }

    ~ScopedReadbackFaults() {
        vkQueueSubmit2 = m_submit;
        vkGetSemaphoreCounterValue = m_counter;
        vkGetPhysicalDeviceProperties2 = m_properties;
        vkAllocateCommandBuffers = m_allocateCommands;
        MaxBufferBytes.reset();
        SubmitCalls = 0;
        CommandAllocations = 0;
        SubmitResult = VK_SUCCESS;
        CounterResult = VK_SUCCESS;
    }

    inline static VkResult SubmitResult = VK_SUCCESS;
    inline static VkResult CounterResult = VK_SUCCESS;
    inline static std::optional<std::uint64_t> MaxBufferBytes;
    inline static std::uint32_t SubmitCalls = 0;
    inline static std::uint32_t CommandAllocations = 0;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue,
                                                 std::uint32_t count,
                                                 const VkSubmitInfo2* submissions,
                                                 VkFence fence) {
        ++SubmitCalls;
        const VkResult result = std::exchange(SubmitResult, VK_SUCCESS);
        return result == VK_SUCCESS ? m_submit(queue, count, submissions, fence) : result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Counter(VkDevice device, VkSemaphore semaphore, std::uint64_t* value) {
        const VkResult result = std::exchange(CounterResult, VK_SUCCESS);
        return result == VK_SUCCESS ? m_counter(device, semaphore, value) : result;
    }

    static VKAPI_ATTR void VKAPI_CALL Properties(VkPhysicalDevice device, VkPhysicalDeviceProperties2* properties) {
        m_properties(device, properties);
        if (MaxBufferBytes && properties->pNext != nullptr) {
            auto* extension = static_cast<VkBaseOutStructure*>(properties->pNext);
            if (extension->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES) {
                static_cast<VkPhysicalDeviceMaintenance4Properties*>(properties->pNext)->maxBufferSize =
                        *MaxBufferBytes;
            }
        }
    }

    static VKAPI_ATTR VkResult VKAPI_CALL AllocateCommands(VkDevice device,
                                                           const VkCommandBufferAllocateInfo* info,
                                                           VkCommandBuffer* buffers) {
        ++CommandAllocations;
        return m_allocateCommands(device, info, buffers);
    }

private:
    inline static PFN_vkQueueSubmit2 m_submit = nullptr;
    inline static PFN_vkGetSemaphoreCounterValue m_counter = nullptr;
    inline static PFN_vkGetPhysicalDeviceProperties2 m_properties = nullptr;
    inline static PFN_vkAllocateCommandBuffers m_allocateCommands = nullptr;
};

// One reusable native slot per resource kind, with the real Graphics registry
// assigning logical generations independently of the deliberately recycled IDs.
class ReadbackBackend final: public NVulkan::IVulkanReadbackBackend {
public:
    ReadbackBackend(NVulkan::VulkanMemoryAllocator& allocator, const NVulkan::VulkanSubmissionManager& submissions)
        : Capabilities(allocator.GetDevice().GetGraphicsCapabilities())
        , QueueEpoch(submissions.GetQueueEpoch())
        , m_allocator(allocator) {
    }

    const NGraphics::GraphicsCapabilities& GetCapabilities() const noexcept override {
        return Capabilities;
    }

    std::uint64_t GetReadbackQueueEpoch() const noexcept override {
        return QueueEpoch;
    }

    std::uint64_t CreateBuffer(const NGraphics::BufferDescriptor& descriptor) override {
        m_buffer = NVulkan::CreateVulkanBuffer(m_allocator, descriptor);
        return 1;
    }

    void DestroyBuffer(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
        m_buffer = {};
    }

    std::uint64_t CreateImage(const NGraphics::ImageDescriptor& descriptor) override {
        m_image = NVulkan::CreateVulkanImage(m_allocator, descriptor);
        return 1;
    }

    void DestroyImage(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
        m_image = {};
    }

    const NVulkan::VulkanBufferAllocation& GetReadbackBuffer(std::uint64_t id) const override {
        EXPECT_EQ(id, 1U);
        ++ReadbackLookups;
        return m_buffer;
    }

    const NVulkan::VulkanImageAllocation& GetReadbackImage(std::uint64_t id) const override {
        EXPECT_EQ(id, 1U);
        ++ReadbackLookups;
        return m_image;
    }

    NVulkan::VulkanBufferAllocation& Buffer() {
        return m_buffer;
    }

    const NVulkan::VulkanImageAllocation& Image() const {
        return m_image;
    }

    std::uint64_t SubmitFrame(NGraphics::FrameSubmission) override {
        return 0;
    }

    bool IsCompleted(std::uint64_t) const override {
        return false;
    }

    std::uint64_t CreateGraphicsPipeline(const NGraphics::GraphicsPipelineDescriptor&) override {
        return 0;
    }
    void DestroyGraphicsPipeline(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateImageView(const NGraphics::ImageViewDescriptor&) override {
        return 0;
    }
    void DestroyImageView(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }
    std::uint64_t CreateSampler(const NGraphics::SamplerDescriptor&) override {
        return 0;
    }
    void DestroySampler(std::uint64_t, std::optional<std::uint64_t>) noexcept override {
    }

public:
    NGraphics::GraphicsCapabilities Capabilities;
    std::uint64_t QueueEpoch;
    mutable std::uint32_t ReadbackLookups = 0;

private:
    NVulkan::VulkanMemoryAllocator& m_allocator;
    NVulkan::VulkanBufferAllocation m_buffer;
    NVulkan::VulkanImageAllocation m_image;
};

class ReadbackGraphics {
public:
    ReadbackGraphics(NVulkan::VulkanMemoryAllocator& allocator, const NVulkan::VulkanSubmissionManager& submissions)
        : ReadbackGraphics(std::make_unique<ReadbackBackend>(allocator, submissions)) {
    }

private:
    explicit ReadbackGraphics(std::unique_ptr<ReadbackBackend> backend)
        : Backend(*backend)
        , Graphics(NGraphics::NBackend::CreateGraphicsForBackend(std::move(backend), {.Presentation = false})) {
    }

public:
    ReadbackBackend& Backend;
    NGraphics::Graphics Graphics;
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

    [[nodiscard]] static NGraphics::BufferHandle MakeBuffer(NGraphics::Graphics& graphics) {
        return graphics.CreateBuffer(
                {.SizeBytes = PATTERN.size(),
                 .Usage = NGraphics::EBufferUsage::TransferSource | NGraphics::EBufferUsage::TransferDestination,
                 .Access = NGraphics::EBufferAccess::GpuRead | NGraphics::EBufferAccess::GpuWrite});
    }

    [[nodiscard]] static NGraphics::ImageHandle MakeImage(NGraphics::Graphics& graphics) {
        return graphics.CreateImage(
                {.Extent = {.Width = 6, .Height = 4},
                 .MipLevels = 2,
                 .ArrayLayers = 1,
                 .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::TransferSource,
                 .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite)});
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

TEST_F(VulkanReadback, RejectsInvalidForeignAndRecycledHandlesBeforeNativeLookup) {
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    ReadbackGraphics resources{*m_allocator, submissions};
    ReadbackGraphics foreign{*m_allocator, submissions};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend};
    const NGraphics::BufferHandle staleBuffer = MakeBuffer(resources.Graphics);
    const NGraphics::ImageHandle staleImage = MakeImage(resources.Graphics);
    resources.Graphics.DestroyBuffer(staleBuffer);
    resources.Graphics.DestroyImage(staleImage);
    const NGraphics::BufferHandle liveBuffer = MakeBuffer(resources.Graphics);
    const NGraphics::ImageHandle liveImage = MakeImage(resources.Graphics);
    const NGraphics::BufferHandle foreignBuffer = MakeBuffer(foreign.Graphics);
    const NGraphics::ImageHandle foreignImage = MakeImage(foreign.Graphics);
    ASSERT_EQ(liveBuffer.GetValue(), staleBuffer.GetValue());
    ASSERT_EQ(liveImage.GetValue(), staleImage.GetValue());
    ASSERT_NE(liveBuffer.GetGeneration(), staleBuffer.GetGeneration());
    ASSERT_NE(liveImage.GetGeneration(), staleImage.GetGeneration());
    const ScopedReadbackFaults faults;

    for (NGraphics::BufferHandle handle: {NGraphics::BufferHandle{}, staleBuffer, foreignBuffer}) {
        EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, handle, {.SizeBytes = 1}), NCommon::Exception);
    }
    for (NGraphics::ImageHandle handle: {NGraphics::ImageHandle{}, staleImage, foreignImage}) {
        EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, handle, {}), NCommon::Exception);
    }
    EXPECT_THROW((void)readbacks.ReadBuffer(foreign.Graphics, foreignBuffer, {.SizeBytes = 1}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadImage(foreign.Graphics, foreignImage, {}), NCommon::Exception);
    EXPECT_EQ(resources.Backend.ReadbackLookups, 0U);
    EXPECT_EQ(foreign.Backend.ReadbackLookups, 0U);
    EXPECT_EQ(ScopedReadbackFaults::CommandAllocations, 0U);
    EXPECT_EQ(ScopedReadbackFaults::SubmitCalls, 0U);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
}

TEST_F(VulkanReadback, RejectsStaleDeviceAndForeignOrInvalidQueueEpochBeforeNativeLookup) {
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanSubmissionManager foreignTimeline{*m_device};
    ReadbackGraphics resources{*m_allocator, submissions};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend};
    const NGraphics::BufferHandle buffer = MakeBuffer(resources.Graphics);
    const NGraphics::ImageHandle image = MakeImage(resources.Graphics);
    const ScopedReadbackFaults faults;

    const std::uint64_t deviceEpoch = resources.Backend.Capabilities.DeviceEpoch;
    ++resources.Backend.Capabilities.DeviceEpoch;
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, buffer, {.SizeBytes = 1}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {}), NCommon::Exception);
    resources.Backend.Capabilities.DeviceEpoch = deviceEpoch;

    ASSERT_NE(submissions.GetQueueEpoch(), foreignTimeline.GetQueueEpoch());
    for (std::uint64_t epoch: {std::uint64_t{0}, foreignTimeline.GetQueueEpoch()}) {
        resources.Backend.QueueEpoch = epoch;
        EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, buffer, {.SizeBytes = 1}), NCommon::Exception);
        EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {}), NCommon::Exception);
    }
    EXPECT_EQ(resources.Backend.ReadbackLookups, 0U);
    EXPECT_EQ(ScopedReadbackFaults::CommandAllocations, 0U);
    EXPECT_EQ(ScopedReadbackFaults::SubmitCalls, 0U);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
}

TEST_F(VulkanReadback, EnforcesTheDeviceMaxBufferSizeAtTheBoundary) {
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanUploadManager uploads{*m_device, *m_allocator, submissions, m_states};
    ReadbackGraphics resources{*m_allocator, submissions};
    const NGraphics::BufferHandle buffer = MakeBuffer(resources.Graphics);
    (void)uploads.UploadBuffer(resources.Backend.Buffer(), PATTERN);
    const ScopedReadbackFaults faults;
    ScopedReadbackFaults::MaxBufferBytes = 8;
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend, PATTERN.size()};

    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, buffer, {.SizeBytes = 9}), NCommon::Exception);
    EXPECT_EQ(ScopedReadbackFaults::CommandAllocations, 0U);
    EXPECT_EQ(ScopedReadbackFaults::SubmitCalls, 0U);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);

    const NGraphics::ReadbackOperation operation = readbacks.ReadBuffer(resources.Graphics, buffer, {.SizeBytes = 8});
    EXPECT_EQ(ScopedReadbackFaults::CommandAllocations, 1U);
    EXPECT_EQ(ScopedReadbackFaults::SubmitCalls, 1U);
    WaitThrough(submissions);
    readbacks.Poll();
    EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::READY);
    EXPECT_TRUE(std::ranges::equal(operation.GetBytes(), std::span{PATTERN}.first<8>()));
}

TEST_F(VulkanReadback, ExactCompletionCancellationBudgetAndRecycle) {
    TimelineGate gate{m_device->GetHandle()};
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanUploadManager uploads{*m_device, *m_allocator, submissions, m_states};
    ReadbackGraphics resources{*m_allocator, submissions};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend, 24};
    NVulkan::VulkanFrameContextRing frames{*m_device, 2};
    GateRelease releaseGate{gate};
    const NGraphics::BufferHandle source = MakeBuffer(resources.Graphics);
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = 0}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics,
                                            source,
                                            {.OffsetBytes = std::numeric_limits<std::uint64_t>::max(),
                                             .SizeBytes = std::numeric_limits<std::uint64_t>::max()}),
                 NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.OffsetBytes = 15, .SizeBytes = 2}),
                 NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = 1}), NCommon::Exception);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);

    (void)uploads.UploadBuffer(resources.Backend.Buffer(), PATTERN);
    const std::weak_ptr<void> nativeLifetime = resources.Backend.Buffer().GetRetentionToken();
    ASSERT_NE(frames.TryAcquire({.FrameIndex = 0, .FrameSlotIndex = 0}, nullptr), nullptr);
    (void)submissions.SubmitGraphics(
            {.WaitSemaphores = {gate.WaitInfo(1)}, .CommandBuffers = {}, .SignalSemaphores = {}});
    std::shared_ptr<const int> firstResource = std::make_shared<const int>(1);
    const std::weak_ptr<const int> firstLifetime = firstResource;
    const NGraphics::ReadbackOperation first = readbacks.ReadBuffer(resources.Graphics,
                                                                    source,
                                                                    {.OffsetBytes = 1, .SizeBytes = 11},
                                                                    {1, std::move(firstResource)});
    const NVulkan::VulkanQueueCompletion firstMarker = submissions.SubmitGraphics({});
    frames.MarkSubmitted({.FrameIndex = 0, .FrameSlotIndex = 0}, firstMarker.Value);
    ASSERT_NE(frames.TryAcquire({.FrameIndex = 1, .FrameSlotIndex = 1}, nullptr), nullptr);
    (void)submissions.SubmitGraphics(
            {.WaitSemaphores = {gate.WaitInfo(2)}, .CommandBuffers = {}, .SignalSemaphores = {}});
    std::shared_ptr<const int> secondResource = std::make_shared<const int>(2);
    const std::weak_ptr<const int> secondLifetime = secondResource;
    const NGraphics::ReadbackOperation cancelled = readbacks.ReadBuffer(resources.Graphics,
                                                                        source,
                                                                        {.OffsetBytes = 3, .SizeBytes = 13},
                                                                        {2, std::move(secondResource)});
    const NVulkan::VulkanQueueCompletion secondMarker = submissions.SubmitGraphics({});
    frames.MarkSubmitted({.FrameIndex = 1, .FrameSlotIndex = 1}, secondMarker.Value);
    std::jthread worker([first, cancelled] {
        EXPECT_EQ(first.GetStatus(), NGraphics::EReadbackStatus::PENDING);
        EXPECT_TRUE(first.GetBytes().empty());
        EXPECT_TRUE(cancelled.Cancel());
    });
    worker.join();
    EXPECT_EQ(readbacks.GetPendingBytes(), 24U);
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = 1}), NCommon::Exception);
    resources.Graphics.DestroyBuffer(source);
    const NGraphics::BufferHandle replacement = MakeBuffer(resources.Graphics);
    EXPECT_EQ(source.GetValue(), replacement.GetValue());
    EXPECT_NE(source.GetGeneration(), replacement.GetGeneration());
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = 8}), NCommon::Exception);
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

    std::array reversed = PATTERN;
    std::ranges::reverse(reversed);
    (void)uploads.UploadBuffer(resources.Backend.Buffer(), reversed);
    for (int round = 0; round < 32; ++round) {
        const NGraphics::ReadbackOperation left =
                readbacks.ReadBuffer(resources.Graphics, replacement, {.SizeBytes = 8});
        const NGraphics::ReadbackOperation right =
                readbacks.ReadBuffer(resources.Graphics, replacement, {.OffsetBytes = 8, .SizeBytes = 8});
        WaitThrough(submissions);
        readbacks.Poll();
        EXPECT_TRUE(std::ranges::equal(left.GetBytes(), std::span{reversed}.first<8>()));
        EXPECT_TRUE(std::ranges::equal(right.GetBytes(), std::span{reversed}.last<8>()));
        EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
    }
    EXPECT_TRUE(std::ranges::equal(first.GetBytes(), std::span{PATTERN}.subspan(1, 11)));
}

TEST_F(VulkanReadback, CopiesOneMipFromTheCheckedImage) {
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanFrameContextRing frames{*m_device, 1};
    ReadbackGraphics resources{*m_allocator, submissions};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend, 24};
    const NGraphics::ImageHandle image = MakeImage(resources.Graphics);
    const NVulkan::VulkanImageAllocation& native = resources.Backend.Image();
    EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {.MipLevel = 2}), NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {.MipLevel = 1, .ArrayLayer = 1}),
                 NCommon::Exception);
    EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {.MipLevel = 1, .ArrayLayer = 0}),
                 NCommon::Exception);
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
            .baseArrayLayer = 0,
            .layerCount = 1,
    };
    const std::optional<VkImageMemoryBarrier2> barrier = m_states.TransitionImage({
            .Image = native.GetImage(),
            .Usage = NVulkan::EVulkanResourceUsage::TransferWrite,
            .SubresourceRange = range,
    });
    ASSERT_TRUE(barrier);
    NVulkan::RecordVulkanResourceBarrier(command, *barrier);
    const VkClearColorValue color{.float32 = {1.0F, 0.0F, 1.0F, 1.0F}};
    vkCmdClearColorImage(command, native.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    ASSERT_EQ(vkEndCommandBuffer(command), VK_SUCCESS);
    const NVulkan::VulkanQueueCompletion fill = submissions.SubmitGraphics({
            .WaitSemaphores = {},
            .CommandBuffers = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                .pNext = nullptr,
                                .commandBuffer = command,
                                .deviceMask = 0}},
            .SignalSemaphores = {},
            .ResourceUses = {native.GetRetentionToken()},
    });
    frames.MarkSubmitted({.FrameIndex = 0, .FrameSlotIndex = 0}, fill.Value);

    const NGraphics::ReadbackOperation operation =
            readbacks.ReadImage(resources.Graphics, image, {.MipLevel = 1, .ArrayLayer = 0});
    EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {.MipLevel = 0, .ArrayLayer = 0}),
                 NCommon::Exception);
    VkImageSubresourceRange other = range;
    other.baseMipLevel = 0;
    EXPECT_FALSE(m_states.GetImageState(native.GetImage(), other));
    const std::weak_ptr<void> imageLifetime = native.GetRetentionToken();
    resources.Graphics.DestroyImage(image);
    const NGraphics::ImageHandle replacement = MakeImage(resources.Graphics);
    EXPECT_EQ(image.GetValue(), replacement.GetValue());
    EXPECT_NE(image.GetGeneration(), replacement.GetGeneration());
    EXPECT_THROW((void)readbacks.ReadImage(resources.Graphics, image, {.MipLevel = 1, .ArrayLayer = 0}),
                 NCommon::Exception);
    EXPECT_FALSE(imageLifetime.expired());
    WaitThrough(submissions);
    readbacks.Poll();
    EXPECT_TRUE(imageLifetime.expired());
    EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::READY);
    ASSERT_EQ(operation.GetBytes().size(), 24U);
    const std::array pixel{std::byte{0xFF}, std::byte{0x00}, std::byte{0xFF}, std::byte{0xFF}};
    for (std::size_t offset = 0; offset < operation.GetBytes().size(); offset += pixel.size()) {
        EXPECT_TRUE(std::ranges::equal(operation.GetBytes().subspan(offset, pixel.size()), pixel));
    }
}

TEST_F(VulkanReadback, ManagerDestructionLeavesPendingNativeUsesRetiredByTheQueue) {
    TimelineGate gate{m_device->GetHandle()};
    NVulkan::VulkanSubmissionManager submissions{*m_device};
    NVulkan::VulkanUploadManager uploads{*m_device, *m_allocator, submissions, m_states};
    ReadbackGraphics resources{*m_allocator, submissions};
    GateRelease releaseGate{gate};
    const NGraphics::BufferHandle source = MakeBuffer(resources.Graphics);
    (void)uploads.UploadBuffer(resources.Backend.Buffer(), PATTERN);
    WaitThrough(submissions);
    uploads.ReleaseCompleted();

    const std::weak_ptr<void> nativeLifetime = resources.Backend.Buffer().GetRetentionToken();
    NGraphics::ReadbackOperation operation;
    (void)submissions.SubmitGraphics(
            {.WaitSemaphores = {gate.WaitInfo(1)}, .CommandBuffers = {}, .SignalSemaphores = {}});
    {
        NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend};
        operation = readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = PATTERN.size()});
        resources.Graphics.DestroyBuffer(source);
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
    ReadbackGraphics resources{*m_allocator, submissions};
    NVulkan::VulkanReadbackManager readbacks{*m_allocator, submissions, resources.Backend, PATTERN.size()};
    const NGraphics::BufferHandle source = MakeBuffer(resources.Graphics);
    (void)uploads.UploadBuffer(resources.Backend.Buffer(), PATTERN);
    WaitThrough(submissions);
    uploads.ReleaseCompleted();
    ScopedReadbackFaults faults;
    ScopedReadbackFaults::SubmitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = PATTERN.size()}),
                 NCommon::Exception);
    EXPECT_EQ(readbacks.GetPendingBytes(), 0U);
    const std::optional<NVulkan::VulkanBufferState> state =
            m_states.GetBufferState(resources.Backend.Buffer().GetBuffer(), 0, PATTERN.size());
    ASSERT_TRUE(state);
    EXPECT_EQ(state->AccessMask, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    const NGraphics::ReadbackOperation lost =
            readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = PATTERN.size()});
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
    EXPECT_THROW((void)readbacks.ReadBuffer(resources.Graphics, source, {.SizeBytes = PATTERN.size()}),
                 NCommon::Exception);
}

#if defined(GRAPHICS_ENGINE_TEST_PRESENTATION_READBACK)

class VulkanPresentationReadback: public testing::Test {
protected:
    void SetUp() override {
        const bool required = std::getenv("GRAPHICS_ENGINE_REQUIRE_COMPUTE_VULKAN") != nullptr;
        try {
            m_runtime = std::make_unique<NWindow::WindowRuntime>();
            NWindow::WindowConfig config{NWindow::EWindowType::GLFW};
            config.Size = {.Width = 128, .Height = 96};
            m_window = std::make_unique<NWindow::Window>(config);
            m_graphics = NGraphics::CreatePresentationGraphics(
                    *m_window,
                    {.RequireValidation = required, .ValidationErrorHandler = [this](std::string_view message) {
                         ++m_validationErrors;
                         ADD_FAILURE() << message;
                     }});
        } catch (const NCommon::Exception& error) {
            ASSERT_FALSE(required) << error.what();
            ASSERT_EQ(m_validationErrors.load(), 0U);
            const std::string_view message = error.GetMessage();
            ASSERT_TRUE(message.contains("Failed to initialize GLFW") ||
                        message.contains("Failed to create GLFW window") ||
                        message.contains("Failed to get GLFW Vulkan instance extensions") ||
                        message.contains("validation layer") ||
                        message.contains("No suitable Vulkan physical device") || message.contains("Vulkan loader"))
                    << error.what();
            GTEST_SKIP() << error.what();
        }
    }

    void TearDown() override {
        m_graphics.reset();
        m_window.reset();
        m_runtime.reset();
        EXPECT_EQ(m_validationErrors.load(), 0U);
    }

    static NGraphics::BufferHandle MakeBuffer(NGraphics::Graphics& graphics) {
        return graphics.CreateBuffer(
                {.SizeBytes = PATTERN.size(),
                 .Usage = NGraphics::EBufferUsage::TransferSource | NGraphics::EBufferUsage::TransferDestination,
                 .Access = NGraphics::EBufferAccess::GpuRead | NGraphics::EBufferAccess::GpuWrite});
    }

    static NGraphics::ImageHandle MakeImage(NGraphics::Graphics& graphics) {
        return graphics.CreateImage(
                {.Extent = {.Width = 6, .Height = 4},
                 .MipLevels = 2,
                 .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::TransferSource,
                 .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite)});
    }

    static void FillMip(const NVulkan::VulkanPresentationContext& context,
                        NVulkan::VulkanFrameContextRing& frames,
                        const NVulkan::VulkanImageAllocation& image) {
        NVulkan::VulkanFrameContext* frame = frames.TryAcquire({.FrameIndex = 0, .FrameSlotIndex = 0}, nullptr);
        ASSERT_NE(frame, nullptr);
        VkCommandBufferAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocation.commandPool = frame->GetCommandPool();
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 1;
        VkCommandBuffer command = VK_NULL_HANDLE;
        ASSERT_EQ(vkAllocateCommandBuffers(context.Device.GetHandle(), &allocation, &command), VK_SUCCESS);
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        ASSERT_EQ(vkBeginCommandBuffer(command, &begin), VK_SUCCESS);
        const VkImageSubresourceRange range{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 1,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
        };
        NVulkan::VulkanResourceStateTracker& states = context.Allocator.GetResourceStates();
        NVulkan::VulkanResourceStateTracker::Transaction transaction = states.BeginTransaction();
        const std::optional<VkImageMemoryBarrier2> barrier = states.TransitionImage({
                .Image = image.GetImage(),
                .Usage = NVulkan::EVulkanResourceUsage::TransferWrite,
                .SubresourceRange = range,
        });
        ASSERT_TRUE(barrier);
        NVulkan::RecordVulkanResourceBarrier(command, *barrier);
        const VkClearColorValue color{.float32 = {1.0F, 0.0F, 1.0F, 1.0F}};
        vkCmdClearColorImage(command, image.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        ASSERT_EQ(vkEndCommandBuffer(command), VK_SUCCESS);
        VkCommandBufferSubmitInfo commandInfo{};
        commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        commandInfo.commandBuffer = command;
        NVulkan::VulkanQueueSubmitInfo submit;
        submit.CommandBuffers = {commandInfo};
        submit.ResourceUses = {image.GetRetentionToken()};
        const NVulkan::VulkanQueueCompletion completion = context.Submissions.SubmitGraphics(submit);
        frames.MarkSubmitted({.FrameIndex = 0, .FrameSlotIndex = 0}, completion.Value);
        transaction.Commit();
    }

    static void WaitThrough(NVulkan::VulkanSubmissionManager& submissions) {
        submissions.Wait(submissions.SubmitGraphics({}), WAIT_TIMEOUT_NS);
    }

protected:
    std::unique_ptr<NGraphics::Graphics> m_graphics;

private:
    std::atomic<unsigned> m_validationErrors = 0;
    std::unique_ptr<NWindow::WindowRuntime> m_runtime;
    std::unique_ptr<NWindow::Window> m_window;
};

TEST_F(VulkanPresentationReadback, UploadsBatchAcrossMipsCubeFacesAndArrayLayers) {
    using NVulkan::VulkanPresentationAccess;
    const NVulkan::VulkanPresentationContext context = VulkanPresentationAccess::GetContext(*m_graphics);
    const NGraphics::ImageUsageFlags usage = NGraphics::EImageUsage::TransferDestination |
                                             NGraphics::EImageUsage::TransferSource | NGraphics::EImageUsage::Sampled;
    const NGraphics::ImageAccessFlags access = NGraphics::EImageAccess::GpuRead | NGraphics::EImageAccess::GpuWrite;
    const std::array descriptors{
            NGraphics::ImageDescriptor{.Extent = {.Width = 2, .Height = 2}, .Usage = usage, .Access = access},
            NGraphics::ImageDescriptor{.Extent = {.Width = 2048, .Height = 4},
                                       .MipLevels = 12,
                                       .Usage = usage,
                                       .Access = access},
            NGraphics::ImageDescriptor{.Extent = {.Width = 4, .Height = 4},
                                       .ArrayLayers = 6,
                                       .Usage = usage,
                                       .Access = access,
                                       .CubeCompatible = true},
            NGraphics::ImageDescriptor{.Extent = {.Width = 2, .Height = 2},
                                       .ArrayLayers = 16,
                                       .Usage = usage,
                                       .Access = access},
    };
    std::vector<std::vector<std::byte>> sources;
    std::vector<NGraphics::ImageHandle> images;
    std::vector<NGraphics::ImageUpload> uploads;
    for (const NGraphics::ImageDescriptor& descriptor: descriptors) {
        const NGraphics::ImageHandle image = m_graphics->CreateImage(descriptor);
        images.push_back(image);
        for (std::uint32_t layer = 0; layer < descriptor.ArrayLayers; ++layer) {
            for (std::uint32_t mip = 0; mip < descriptor.MipLevels; ++mip) {
                const std::uint32_t width = std::max(1U, descriptor.Extent.Width >> mip);
                const std::uint32_t height = std::max(1U, descriptor.Extent.Height >> mip);
                const std::size_t pitch = (width + 1) * 4;
                const std::byte marker = static_cast<std::byte>(uploads.size() + 1);
                std::vector<std::byte>& bytes = sources.emplace_back(pitch * height, std::byte{0});
                for (std::size_t row = 0; row < height; ++row) {
                    std::fill_n(bytes.data() + row * pitch + 4, width * 4, marker);
                }
                uploads.push_back({.Destination = image,
                                   .Bytes = bytes,
                                   .Region = {.MipLevel = mip,
                                              .ArrayLayer = layer,
                                              .Width = width,
                                              .Height = height,
                                              .SourceOffsetBytes = 4,
                                              .RowPitchBytes = pitch}});
            }
        }
    }

    // A cube-compatible allocation must also accept an actual cube image view.
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = VulkanPresentationAccess::GetImage(*m_graphics, images[2]).GetImage();
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
    VkImageView view = VK_NULL_HANDLE;
    ASSERT_EQ(vkCreateImageView(context.Device.GetHandle(), &viewInfo, nullptr, &view), VK_SUCCESS);
    vkDestroyImageView(context.Device.GetHandle(), view, nullptr);

    const NVulkan::VulkanQueueCompletion before = context.Submissions.SubmitGraphics({});
    const NGraphics::CompletionPoint completion = m_graphics->UploadImages(uploads);
    EXPECT_EQ(completion.GetValue(), before.Value + 1);
    const NGraphics::CompletionSet set{completion};
    context.Submissions.Wait({.Value = completion.GetValue()}, WAIT_TIMEOUT_NS);
    EXPECT_EQ(m_graphics->GetCompletionStatus(set), NGraphics::ECompletionStatus::SUCCEEDED);
    m_graphics->PollUploads();

    std::vector<NGraphics::ReadbackOperation> reads;
    reads.reserve(uploads.size());
    for (const NGraphics::ImageUpload& upload: uploads) {
        reads.push_back(
                m_graphics->ReadImage(upload.Destination,
                                      {.MipLevel = upload.Region.MipLevel, .ArrayLayer = upload.Region.ArrayLayer}));
    }
    WaitThrough(context.Submissions);
    m_graphics->PollReadbacks();
    for (std::size_t index = 0; index < reads.size(); ++index) {
        const NGraphics::ImageUploadRegion& region = uploads[index].Region;
        const std::span<const std::byte> result = reads[index].GetBytes();
        ASSERT_EQ(reads[index].GetStatus(), NGraphics::EReadbackStatus::READY);
        ASSERT_EQ(result.size(), region.Width * region.Height * 4U);
        const std::byte marker = static_cast<std::byte>(index + 1);
        EXPECT_TRUE(std::ranges::all_of(result, [marker](std::byte value) { return value == marker; }))
                << "copy " << index;
    }
}

TEST_F(VulkanPresentationReadback, MemoryBudgetReportsCommittedWorkUntilExactRetirement) {
    const NVulkan::VulkanPresentationContext context = NVulkan::VulkanPresentationAccess::GetContext(*m_graphics);
    const auto gate = std::make_shared<TimelineGate>(context.Device.GetHandle());
    const GateRelease releaseGate{*gate};
    NVulkan::VulkanQueueSubmitInfo gatedSubmit{};
    gatedSubmit.ResourceUses = {gate};
    gatedSubmit.WaitSemaphores = {gate->WaitInfo(1)};
    (void)context.Submissions.SubmitGraphics(gatedSubmit);

    m_graphics->RefreshMemoryBudget();
    const auto baseline = m_graphics->GetMemoryBudgetSnapshot();
    ASSERT_NE(baseline, nullptr);
    ASSERT_FALSE(baseline->Heaps.empty());
    VmaAllocatorInfo allocatorInfo{};
    vmaGetAllocatorInfo(context.Allocator.GetHandle(), &allocatorInfo);
    std::uint32_t extensionCount = 0;
    ASSERT_EQ(vkEnumerateDeviceExtensionProperties(allocatorInfo.physicalDevice, nullptr, &extensionCount, nullptr),
              VK_SUCCESS);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    ASSERT_EQ(vkEnumerateDeviceExtensionProperties(allocatorInfo.physicalDevice,
                                                   nullptr,
                                                   &extensionCount,
                                                   extensions.data()),
              VK_SUCCESS);
    const bool hasDriverBudget = std::ranges::any_of(extensions, [](const VkExtensionProperties& extension) {
        return std::string_view{extension.extensionName} == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    });
    const std::vector<NGraphics::MemoryHeapBudget> withoutDriverBudget = context.Allocator.SampleHeapBudgets(false);
    ASSERT_EQ(withoutDriverBudget.size(), baseline->Heaps.size());
    for (std::size_t index = 0; index < baseline->Heaps.size(); ++index) {
        const NGraphics::MemoryHeapBudget& heap = baseline->Heaps[index];
        EXPECT_TRUE(heap.Reserved.CurrentBytes.has_value());
        EXPECT_EQ(heap.BudgetBytes.has_value(), hasDriverBudget);
        EXPECT_EQ(heap.Used.CurrentBytes.has_value(), hasDriverBudget);
        if (heap.BudgetBytes) {
            EXPECT_GT(*heap.BudgetBytes, 0U);
        }
        EXPECT_EQ(withoutDriverBudget[index].BudgetBytes, std::nullopt);
        EXPECT_EQ(withoutDriverBudget[index].Used.CurrentBytes, std::nullopt);
        EXPECT_EQ(withoutDriverBudget[index].Reserved.CurrentBytes, heap.Reserved.CurrentBytes);
    }
    EXPECT_EQ(baseline->StagingPending.CurrentBytes, 0U);
    EXPECT_EQ(baseline->RetiredAwaitingCompletion.CurrentBytes, 0U);

    const NGraphics::ImageHandle image = m_graphics->CreateImage({
            .Extent = {.Width = 2, .Height = 2},
            .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::TransferSource,
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite),
    });
    const NVulkan::VulkanImageAllocation& allocation = NVulkan::VulkanPresentationAccess::GetImage(*m_graphics, image);
    const std::weak_ptr<void> lifetime = allocation.GetRetentionToken();
    const std::uint64_t imageBytes = allocation.GetAllocationSizeBytes();
    const NGraphics::BufferHandle scratch = m_graphics->CreateBuffer({
            .SizeBytes = PATTERN.size(),
            .Usage = NGraphics::BufferUsage(NGraphics::EBufferUsage::TransferSource),
            .Access = NGraphics::BufferAccess(NGraphics::EBufferAccess::CpuWrite),
            .Lifetime = NGraphics::EBufferLifetime::FrameLocal,
    });
    const std::uint64_t scratchBytes =
            NVulkan::VulkanPresentationAccess::GetBuffer(*m_graphics, scratch).GetAllocationSizeBytes();

    const NGraphics::ImageUpload upload{
            .Destination = image,
            .Bytes = PATTERN,
            .Region = {.Width = 2, .Height = 2},
            .FinalUsage = NGraphics::EImageUploadUsage::TRANSFER_SOURCE,
    };
    {
        const ScopedReadbackFaults faults;
        ScopedReadbackFaults::SubmitResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        EXPECT_THROW((void)m_graphics->UploadImages({&upload, 1}), NCommon::Exception);
        EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot(), baseline);
        ScopedReadbackFaults::CounterResult = VK_ERROR_UNKNOWN;
        EXPECT_NO_THROW(m_graphics->RefreshMemoryBudget());
        const auto afterFailure = m_graphics->GetMemoryBudgetSnapshot();
        EXPECT_EQ(afterFailure->StagingPending.CurrentBytes, 0U);
        EXPECT_EQ(afterFailure->Persistent.CurrentBytes, imageBytes);
        EXPECT_EQ(afterFailure->Transient.CurrentBytes, scratchBytes);
    }

    const NGraphics::CompletionPoint completion = m_graphics->UploadImages({&upload, 1});
    gatedSubmit.WaitSemaphores = {gate->WaitInfo(2)};
    (void)context.Submissions.SubmitGraphics(gatedSubmit);
    const NGraphics::ReadbackOperation readback = m_graphics->ReadImage(image, {});
    m_graphics->DestroyImage(image, completion);
    m_graphics->DestroyBuffer(scratch);
    m_graphics->RefreshMemoryBudget();
    const auto pending = m_graphics->GetMemoryBudgetSnapshot();
    EXPECT_EQ(pending->StagingPending.CurrentBytes, 2 * PATTERN.size());
    EXPECT_EQ(pending->RetiredAwaitingCompletion.CurrentBytes, imageBytes);
    EXPECT_EQ(pending->Persistent.CurrentBytes, imageBytes);
    EXPECT_EQ(pending->Transient.CurrentBytes, 0U);
    EXPECT_EQ(pending->Transient.HighWaterBytes, scratchBytes);

    gate->Signal(1);
    context.Submissions.Wait({.Value = completion.GetValue()}, WAIT_TIMEOUT_NS);
    m_graphics->PollUploads();
    m_graphics->PollReadbacks();
    m_graphics->RefreshMemoryBudget();
    const auto held = m_graphics->GetMemoryBudgetSnapshot();
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(held->StagingPending.CurrentBytes, PATTERN.size());
    EXPECT_EQ(held->RetiredAwaitingCompletion.CurrentBytes, imageBytes);
    EXPECT_EQ(held->Persistent.CurrentBytes, 0U);
    EXPECT_EQ(readback.GetStatus(), NGraphics::EReadbackStatus::PENDING);

    const NGraphics::ImageHandle replacement = MakeImage(*m_graphics);
    ASSERT_EQ(replacement.GetValue(), image.GetValue());
    ASSERT_NE(replacement.GetGeneration(), image.GetGeneration());
    m_graphics->DestroyImage(replacement);

    gate->Signal(2);
    WaitThrough(context.Submissions);
    m_graphics->PollUploads();
    m_graphics->PollReadbacks();
    m_graphics->RefreshMemoryBudget();
    const auto reclaimed = m_graphics->GetMemoryBudgetSnapshot();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(reclaimed->StagingPending.CurrentBytes, 0U);
    EXPECT_EQ(reclaimed->RetiredAwaitingCompletion.CurrentBytes, 0U);
    EXPECT_EQ(reclaimed->Persistent.CurrentBytes, 0U);
    EXPECT_EQ(reclaimed->StagingPending.HighWaterBytes, 2 * PATTERN.size());
    EXPECT_EQ(reclaimed->RetiredAwaitingCompletion.HighWaterBytes, imageBytes);
    EXPECT_EQ(pending->Persistent.CurrentBytes, imageBytes);
    EXPECT_TRUE(std::ranges::equal(readback.GetBytes(), PATTERN));
}

TEST_F(VulkanPresentationReadback, UploadRetiresStagingAndDestinationAtExactCompletion) {
    using NVulkan::VulkanPresentationAccess;
    const NVulkan::VulkanPresentationContext context = VulkanPresentationAccess::GetContext(*m_graphics);
    const auto gate = std::make_shared<TimelineGate>(context.Device.GetHandle());
    GateRelease releaseGate{*gate};
    (void)context.Submissions.SubmitGraphics({.WaitSemaphores = {gate->WaitInfo(1)},
                                              .CommandBuffers = {},
                                              .SignalSemaphores = {},
                                              .ResourceUses = {gate}});

    const NGraphics::ImageHandle image = MakeImage(*m_graphics);
    const std::weak_ptr<void> lifetime = VulkanPresentationAccess::GetImage(*m_graphics, image).GetRetentionToken();
    std::array<std::byte, 24> pixels{};
    std::ranges::fill(pixels, std::byte{0x41});
    const std::array first{
            NGraphics::ImageUpload{.Destination = image,
                                   .Bytes = pixels,
                                   .Region = {.MipLevel = 1, .Width = 1, .Height = 2, .RowPitchBytes = 12},
                                   .FinalUsage = NGraphics::EImageUploadUsage::TRANSFER_SOURCE},
            NGraphics::ImageUpload{.Destination = image,
                                   .Bytes = pixels,
                                   .Region = {.MipLevel = 1,
                                              .OffsetX = 1,
                                              .Width = 2,
                                              .Height = 2,
                                              .SourceOffsetBytes = 4,
                                              .RowPitchBytes = 12},
                                   .FinalUsage = NGraphics::EImageUploadUsage::TRANSFER_SOURCE},
    };
    {
        const ScopedReadbackFaults faults;
        ScopedReadbackFaults::SubmitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
        EXPECT_THROW((void)m_graphics->UploadImages(first), NCommon::Exception);
        EXPECT_EQ(ScopedReadbackFaults::SubmitCalls, 1U);
    }
    std::jthread wrongThread([&] {
        NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { (void)m_graphics->UploadImages(first); });
        NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { m_graphics->PollUploads(); });
    });
    wrongThread.join();
    const NGraphics::CompletionPoint firstCompletion = m_graphics->UploadImages(first);
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { (void)m_graphics->UploadImages(first); });
    const NGraphics::ReadbackOperation firstRead = m_graphics->ReadImage(image, {.MipLevel = 1});
    std::ranges::fill(pixels, std::byte{0x62});
    const NGraphics::ImageUpload replacement{
            .Destination = image,
            .Bytes = pixels,
            .Region = {.MipLevel = 1, .Width = 3, .Height = 2},
            .InitialUsage = NGraphics::EImageUploadUsage::TRANSFER_SOURCE,
            .FinalUsage = NGraphics::EImageUploadUsage::TRANSFER_SOURCE,
    };
    const NGraphics::CompletionPoint secondCompletion = m_graphics->UploadImages({&replacement, 1});
    const NGraphics::ReadbackOperation secondRead = m_graphics->ReadImage(image, {.MipLevel = 1});
    EXPECT_GT(secondCompletion.GetValue(), firstCompletion.GetValue());
    EXPECT_FALSE(m_graphics->IsCompleted(firstCompletion));
    EXPECT_EQ(m_graphics->GetCompletionStatus(NGraphics::CompletionSet{secondCompletion}),
              NGraphics::ECompletionStatus::PENDING);
    m_graphics->PollUploads();
    EXPECT_EQ(firstRead.GetStatus(), NGraphics::EReadbackStatus::PENDING);
    EXPECT_TRUE(firstRead.GetBytes().empty());

    m_graphics->DestroyImage(image);
    const NGraphics::ImageHandle reused = MakeImage(*m_graphics);
    EXPECT_EQ(reused.GetValue(), image.GetValue());
    EXPECT_NE(reused.GetGeneration(), image.GetGeneration());
    NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)m_graphics->UploadImages(first); });
    EXPECT_FALSE(lifetime.expired());

    gate->Signal(1);
    WaitThrough(context.Submissions);
    m_graphics->PollReadbacks();
    EXPECT_FALSE(lifetime.expired());
    m_graphics->PollUploads();
    EXPECT_TRUE(lifetime.expired());
    ASSERT_EQ(firstRead.GetBytes().size(), pixels.size());
    ASSERT_EQ(secondRead.GetBytes().size(), pixels.size());
    EXPECT_TRUE(std::ranges::all_of(firstRead.GetBytes(), [](std::byte byte) { return byte == std::byte{0x41}; }));
    EXPECT_TRUE(std::ranges::equal(secondRead.GetBytes(), pixels));
}

TEST_F(VulkanPresentationReadback, UploadsDepthAspectAndReadsMatchingBytes) {
    const NVulkan::VulkanPresentationContext context = NVulkan::VulkanPresentationAccess::GetContext(*m_graphics);
    const NGraphics::ImageHandle image = m_graphics->CreateImage({
            .Extent = {.Width = 2, .Height = 2},
            .Format = NGraphics::EImageFormat::D32_FLOAT,
            .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::TransferSource |
                     NGraphics::EImageUsage::DepthStencilAttachment,
            .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite),
    });
    const std::array depth{0.125F, 0.25F, 0.5F, 1.0F};
    const std::span<const std::byte> bytes = std::as_bytes(std::span{depth});
    const NGraphics::ImageUpload upload{
            .Destination = image,
            .Bytes = bytes,
            .Region = {.Aspect = NGraphics::EImageAspect::Depth, .Width = 2, .Height = 2},
            .FinalUsage = NGraphics::EImageUploadUsage::DEPTH_ATTACHMENT,
    };
    (void)m_graphics->UploadImages({&upload, 1});
    const NGraphics::ReadbackOperation read = m_graphics->ReadImage(image, {});
    WaitThrough(context.Submissions);
    m_graphics->PollReadbacks();
    EXPECT_EQ(read.GetStatus(), NGraphics::EReadbackStatus::READY);
    EXPECT_TRUE(std::ranges::equal(read.GetBytes(), bytes));
    m_graphics->DestroyImage(image);
    m_graphics->PollUploads();
}

TEST_F(VulkanPresentationReadback, UploadsCompressedEdgeBlocksWhenSupported) {
    const NVulkan::VulkanPresentationContext context = NVulkan::VulkanPresentationAccess::GetContext(*m_graphics);
    NGraphics::ImageHandle image;
    try {
        image = m_graphics->CreateImage(
                {.Extent = {.Width = 7, .Height = 5},
                 .Format = NGraphics::EImageFormat::BC1_RGBA_UNORM,
                 .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::Sampled,
                 .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuWrite)});
    } catch (const NCommon::Exception& error) {
        ASSERT_EQ(error.code(), NCommon::EError::UNSUPPORTED) << error.what();
        GTEST_SKIP() << error.what();
    }
    const std::array<std::byte, 48> blocks{};
    const NGraphics::ImageUpload upload{
            .Destination = image,
            .Bytes = blocks,
            .Region = {.Width = 7, .Height = 5, .SourceOffsetBytes = 8, .RowPitchBytes = 24},
    };
    const NGraphics::CompletionPoint completion = m_graphics->UploadImages({&upload, 1});
    context.Submissions.Wait({.Value = completion.GetValue()}, WAIT_TIMEOUT_NS);
    EXPECT_TRUE(m_graphics->IsCompleted(completion));
    m_graphics->DestroyImage(image, completion);
    m_graphics->PollUploads();
}

TEST_F(VulkanPresentationReadback, GraphicsCopiesBufferAndMipAndRetainsRecycledSources) {
    using NVulkan::VulkanPresentationAccess;
    const NVulkan::VulkanPresentationContext context = VulkanPresentationAccess::GetContext(*m_graphics);
    const auto gate = std::make_shared<TimelineGate>(context.Device.GetHandle());
    NVulkan::VulkanUploadManager uploads{context.Device,
                                         context.Allocator,
                                         context.Submissions,
                                         context.Allocator.GetResourceStates()};
    NVulkan::VulkanFrameContextRing frames{context.Device, 1};
    GateRelease releaseGate{*gate};
    const NGraphics::BufferHandle buffer = MakeBuffer(*m_graphics);
    const NGraphics::ImageHandle image = MakeImage(*m_graphics);
    NVulkan::VulkanBufferAllocation& nativeBuffer = VulkanPresentationAccess::GetBuffer(*m_graphics, buffer);
    const NVulkan::VulkanImageAllocation& nativeImage = VulkanPresentationAccess::GetImage(*m_graphics, image);
    const std::weak_ptr<void> bufferLifetime = nativeBuffer.GetRetentionToken();
    const std::weak_ptr<void> imageLifetime = nativeImage.GetRetentionToken();
    const std::uint64_t retiredBytes = nativeBuffer.GetAllocationSizeBytes() + nativeImage.GetAllocationSizeBytes();
    (void)uploads.UploadBuffer(nativeBuffer, PATTERN);
    ASSERT_NO_FATAL_FAILURE(FillMip(context, frames, nativeImage));
    WaitThrough(context.Submissions);
    uploads.ReleaseCompleted();

    (void)context.Submissions.SubmitGraphics({.WaitSemaphores = {gate->WaitInfo(1)},
                                              .CommandBuffers = {},
                                              .SignalSemaphores = {},
                                              .ResourceUses = {gate}});
    const NGraphics::ReadbackOperation bufferRead = m_graphics->ReadBuffer(buffer, {.OffsetBytes = 1, .SizeBytes = 11});
    auto asset = std::make_shared<const int>(42);
    const std::weak_ptr<const int> assetLifetime = asset;
    const NGraphics::ReadbackOperation imageRead =
            m_graphics->ReadImage(image, {.MipLevel = 1, .ArrayLayer = 0}, {1, std::move(asset)});
    const NGraphics::ReadbackOperation cancelled = m_graphics->ReadBuffer(buffer, {.SizeBytes = 4});
    m_graphics->PollReadbacks();
    std::jthread worker([&] {
        EXPECT_EQ(bufferRead.GetStatus(), NGraphics::EReadbackStatus::PENDING);
        EXPECT_EQ(imageRead.GetStatus(), NGraphics::EReadbackStatus::PENDING);
        EXPECT_TRUE(bufferRead.GetBytes().empty());
        EXPECT_TRUE(imageRead.GetBytes().empty());
        NGraphics::ReadbackOperation consumer = cancelled;
        EXPECT_TRUE(consumer.Cancel());
        consumer.Release();
        NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { m_graphics->PollReadbacks(); });
        NTest::ExpectError(NCommon::EError::INVALID_STATE,
                           [&] { (void)m_graphics->ReadBuffer(buffer, {.SizeBytes = 4}); });
    });
    worker.join();

    m_graphics->DestroyBuffer(buffer);
    m_graphics->DestroyImage(image);
    const NGraphics::BufferHandle replacementBuffer = MakeBuffer(*m_graphics);
    const NGraphics::ImageHandle replacementImage = MakeImage(*m_graphics);
    EXPECT_EQ(replacementBuffer.GetValue(), buffer.GetValue());
    EXPECT_NE(replacementBuffer.GetGeneration(), buffer.GetGeneration());
    EXPECT_EQ(replacementImage.GetValue(), image.GetValue());
    EXPECT_NE(replacementImage.GetGeneration(), image.GetGeneration());
    // Another logical registry on the same device supplies foreign handles.
    ReadbackGraphics foreign{context.Allocator, context.Submissions};
    const NGraphics::BufferHandle foreignBuffer = MakeBuffer(foreign.Graphics);
    const NGraphics::ImageHandle foreignImage = MakeImage(foreign.Graphics);
    for (NGraphics::BufferHandle rejected: {NGraphics::BufferHandle{}, buffer, foreignBuffer}) {
        NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT,
                           [&] { (void)m_graphics->ReadBuffer(rejected, {.SizeBytes = 1}); });
    }
    for (NGraphics::ImageHandle rejected: {NGraphics::ImageHandle{}, image, foreignImage}) {
        NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT, [&] { (void)m_graphics->ReadImage(rejected, {}); });
    }
    EXPECT_FALSE(bufferLifetime.expired());
    EXPECT_FALSE(imageLifetime.expired());
    EXPECT_FALSE(assetLifetime.expired());
    m_graphics->RefreshMemoryBudget();
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.CurrentBytes, retiredBytes);
    gate->Signal(1);
    WaitThrough(context.Submissions);
    EXPECT_TRUE(bufferRead.GetBytes().empty());
    EXPECT_TRUE(imageRead.GetBytes().empty());
    m_graphics->PollReadbacks();
    EXPECT_TRUE(bufferLifetime.expired());
    EXPECT_TRUE(imageLifetime.expired());
    EXPECT_TRUE(assetLifetime.expired());
    m_graphics->RefreshMemoryBudget();
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.CurrentBytes, 0U);
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.HighWaterBytes, retiredBytes);

    EXPECT_EQ(bufferRead.GetStatus(), NGraphics::EReadbackStatus::READY);
    EXPECT_TRUE(std::ranges::equal(bufferRead.GetBytes(), std::span{PATTERN}.subspan(1, 11)));
    EXPECT_EQ(imageRead.GetStatus(), NGraphics::EReadbackStatus::READY);
    ASSERT_EQ(imageRead.GetBytes().size(), 24U);
    const std::array pixel{std::byte{0xFF}, std::byte{0x00}, std::byte{0xFF}, std::byte{0xFF}};
    for (std::size_t offset = 0; offset < imageRead.GetBytes().size(); offset += pixel.size()) {
        EXPECT_TRUE(std::ranges::equal(imageRead.GetBytes().subspan(offset, pixel.size()), pixel));
    }
    EXPECT_EQ(cancelled.GetStatus(), NGraphics::EReadbackStatus::CANCELLED);
    EXPECT_TRUE(cancelled.GetBytes().empty());
}

TEST_F(VulkanPresentationReadback, RetiredBudgetMatchesAcceptedSubmissionOwners) {
    using NVulkan::VulkanPresentationAccess;
    const NVulkan::VulkanPresentationContext context = VulkanPresentationAccess::GetContext(*m_graphics);
    const auto gate = std::make_shared<TimelineGate>(context.Device.GetHandle());
    const GateRelease releaseGate{*gate};
    const NGraphics::BufferHandle buffer = MakeBuffer(*m_graphics);
    const NVulkan::VulkanBufferAllocation& native = VulkanPresentationAccess::GetBuffer(*m_graphics, buffer);
    const std::uint64_t bytes = native.GetAllocationSizeBytes();
    const std::shared_ptr<const void> owner = native.GetRetentionToken();
    const std::shared_ptr<const void> alias{owner, &bytes};
    m_graphics->DestroyBuffer(buffer);
    const NGraphics::BufferHandle replacement = MakeBuffer(*m_graphics);
    ASSERT_EQ(replacement.GetValue(), buffer.GetValue());
    ASSERT_NE(replacement.GetGeneration(), buffer.GetGeneration());

    m_graphics->RefreshMemoryBudget();
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.CurrentBytes, 0U);

    NVulkan::VulkanQueueSubmitInfo gatedSubmit{};
    gatedSubmit.ResourceUses = {gate, owner, alias};
    gatedSubmit.WaitSemaphores = {gate->WaitInfo(1)};
    const NVulkan::VulkanQueueCompletion first = context.Submissions.SubmitGraphics(gatedSubmit);
    gatedSubmit.ResourceUses = {gate, alias};
    gatedSubmit.WaitSemaphores = {gate->WaitInfo(2)};
    const NVulkan::VulkanQueueCompletion second = context.Submissions.SubmitGraphics(gatedSubmit);
    m_graphics->RefreshMemoryBudget();
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.CurrentBytes, bytes);

    const auto beforeBusy = m_graphics->GetMemoryBudgetSnapshot();
    std::latch queueLocked{1};
    std::binary_semaphore releaseQueue{0};
    std::jthread holder([&] {
        const NVulkan::VulkanLockedQueue queue = context.Device.LockGraphicsQueue();
        queueLocked.count_down();
        (void)releaseQueue.try_acquire_for(std::chrono::seconds{5});
    });
    queueLocked.wait();
    NTest::ExpectError(NCommon::EError::NOT_READY, [&] { m_graphics->RefreshMemoryBudget(); });
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot(), beforeBusy);
    releaseQueue.release();
    holder.join();

    gate->Signal(1);
    context.Submissions.Wait(first, WAIT_TIMEOUT_NS);
    m_graphics->PollUploads();
    m_graphics->RefreshMemoryBudget();
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.CurrentBytes, bytes);

    gate->Signal(2);
    context.Submissions.Wait(second, WAIT_TIMEOUT_NS);
    m_graphics->PollUploads();
    m_graphics->RefreshMemoryBudget();
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.CurrentBytes, 0U);
    EXPECT_EQ(m_graphics->GetMemoryBudgetSnapshot()->RetiredAwaitingCompletion.HighWaterBytes, bytes);
}

TEST_F(VulkanPresentationReadback, GraphicsRetainsAcceptedWorkThroughSubmitAndQueryFailures) {
    using NVulkan::VulkanPresentationAccess;
    const NVulkan::VulkanPresentationContext context = VulkanPresentationAccess::GetContext(*m_graphics);
    const auto gate = std::make_shared<TimelineGate>(context.Device.GetHandle());
    NVulkan::VulkanUploadManager uploads{context.Device,
                                         context.Allocator,
                                         context.Submissions,
                                         context.Allocator.GetResourceStates()};
    GateRelease releaseGate{*gate};
    const NGraphics::BufferHandle buffer = MakeBuffer(*m_graphics);
    NVulkan::VulkanBufferAllocation& native = VulkanPresentationAccess::GetBuffer(*m_graphics, buffer);
    const std::weak_ptr<void> lifetime = native.GetRetentionToken();
    (void)uploads.UploadBuffer(native, PATTERN);
    WaitThrough(context.Submissions);
    uploads.ReleaseCompleted();
    const ScopedReadbackFaults faults;
    (void)context.Submissions.SubmitGraphics({.WaitSemaphores = {gate->WaitInfo(1)},
                                              .CommandBuffers = {},
                                              .SignalSemaphores = {},
                                              .ResourceUses = {gate}});
    const NGraphics::ReadbackOperation accepted = m_graphics->ReadBuffer(buffer, {.SizeBytes = PATTERN.size()});
    ScopedReadbackFaults::SubmitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    NTest::ExpectError(NCommon::EError::INVALID_STATE,
                       [&] { (void)m_graphics->ReadBuffer(buffer, {.SizeBytes = PATTERN.size()}); });
    m_graphics->DestroyBuffer(buffer);
    ScopedReadbackFaults::CounterResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { m_graphics->PollReadbacks(); });
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(accepted.GetStatus(), NGraphics::EReadbackStatus::PENDING);
    EXPECT_TRUE(accepted.GetBytes().empty());

    gate->Signal(1);
    WaitThrough(context.Submissions);
    // Keep real Vulkan work safe when injecting a device-loss observation.
    ScopedReadbackFaults::CounterResult = VK_ERROR_DEVICE_LOST;
    m_graphics->PollReadbacks();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(accepted.GetStatus(), NGraphics::EReadbackStatus::DEVICE_LOST);
    EXPECT_TRUE(accepted.GetBytes().empty());
}

#endif

} // namespace

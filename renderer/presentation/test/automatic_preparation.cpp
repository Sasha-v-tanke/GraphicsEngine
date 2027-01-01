#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <vulkan.h>

#include <application/runtime/game_output.h>
#include <application/runtime/presentation_runtime.h>
#include <application/runtime/scene_runtime.h>
#include <engine/controller/frame_scheduler.h>
#include <engine/runtime/frame_runtime.h>
#include <graphics/vulkan/memory.h>
#include <graphics/vulkan/test/wsi_result_override.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>
#include <renderer/extraction.h>
#include <renderer/presentation/completion_access.h>
#include <renderer/presentation/presentation.h>
#include <samples/sample_6_textured/scenario.h>
#include <scene/scene_manager.h>

namespace {

using EStatus = NRenderer::EGraphPreparationStatus;
using ESubmissionStatus = NGraphics::EFrameSubmissionStatus;
using NResources::EResourceState;

template<typename T>
T MakeVulkanHandle(std::uintptr_t value) {
    if constexpr (std::is_pointer_v<T>) {
        return reinterpret_cast<T>(value);
    } else {
        return static_cast<T>(value);
    }
}

std::atomic_size_t g_observerTestDestroyCalls{0};
std::atomic_size_t g_observerTestResolverCalls{0};
std::atomic_bool g_observerTestFirstOriginalCall{false};
std::atomic_bool g_observerTestOriginalSawUnrecordedBuffer{false};
NVulkan::NInternal::VulkanBufferDestructionObserver* g_observerTestObserver = nullptr;

struct ObserverTestPointerReset {
    ~ObserverTestPointerReset() {
        g_observerTestObserver = nullptr;
    }
};

VKAPI_ATTR void VKAPI_CALL ObserverTestDestroyBuffer(VkDevice, VkBuffer buffer, const VkAllocationCallbacks*) {
    if (!g_observerTestFirstOriginalCall.exchange(true)) {
        g_observerTestOriginalSawUnrecordedBuffer =
                g_observerTestObserver != nullptr && g_observerTestObserver->GetDestroyCount(buffer) == 0U;
    }
    ++g_observerTestDestroyCalls;
}

VKAPI_ATTR void VKAPI_CALL ObserverTestOtherFunction() {
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ObserverTestResolver(VkDevice device, const char* name) {
    ++g_observerTestResolverCalls;
    if (device == VK_NULL_HANDLE || name == nullptr) {
        return nullptr;
    }
    if (std::string_view{name} == "vkDestroyBuffer") {
        return reinterpret_cast<PFN_vkVoidFunction>(ObserverTestDestroyBuffer);
    }
    return reinterpret_cast<PFN_vkVoidFunction>(ObserverTestOtherFunction);
}

TEST(VulkanMemoryAllocator, ScopedBufferDestructionObserverIsolatedAndConcurrent) {
    using NVulkan::NInternal::ScopedVulkanDeviceFunctionResolver;
    using NVulkan::NInternal::VulkanBufferDestructionObserver;

    g_observerTestDestroyCalls = 0;
    g_observerTestResolverCalls = 0;
    g_observerTestFirstOriginalCall = false;
    g_observerTestOriginalSawUnrecordedBuffer = false;
    const PFN_vkGetDeviceProcAddr globalResolver = vkGetDeviceProcAddr;
    const PFN_vkDestroyBuffer globalDestroyBuffer = vkDestroyBuffer;
    VulkanBufferDestructionObserver observer;
    const VkDevice device = MakeVulkanHandle<VkDevice>(1U);
    const VkDevice wrongDevice = MakeVulkanHandle<VkDevice>(2U);
    const VkBuffer first = MakeVulkanHandle<VkBuffer>(0x101U);
    const VkBuffer second = MakeVulkanHandle<VkBuffer>(0x102U);
    PFN_vkDestroyBuffer destroyBuffer = nullptr;

    {
        ScopedVulkanDeviceFunctionResolver scope{observer, ObserverTestResolver};
        const PFN_vkGetDeviceProcAddr resolver = ScopedVulkanDeviceFunctionResolver::GetResolver();
        ASSERT_NE(resolver, nullptr);
        destroyBuffer = ScopedVulkanDeviceFunctionResolver::GetDestroyBuffer(device);
        ASSERT_NE(destroyBuffer, nullptr);
        EXPECT_EQ(resolver(device, "vkCreateBuffer"), reinterpret_cast<PFN_vkVoidFunction>(ObserverTestOtherFunction));
        EXPECT_EQ(g_observerTestResolverCalls.load(), 2U);

        std::atomic_bool workerUsesOriginalResolver{false};
        std::thread worker{[&] {
            workerUsesOriginalResolver = ScopedVulkanDeviceFunctionResolver::GetResolver() == vkGetDeviceProcAddr;
        }};
        worker.join();
        EXPECT_TRUE(workerUsesOriginalResolver.load());
    }

    EXPECT_EQ(ScopedVulkanDeviceFunctionResolver::GetResolver(), vkGetDeviceProcAddr);
    EXPECT_EQ(vkGetDeviceProcAddr, globalResolver);
    EXPECT_EQ(vkDestroyBuffer, globalDestroyBuffer);
    ASSERT_TRUE(observer.IsRegistered());
    ASSERT_TRUE(observer.Observe(first));
    ASSERT_TRUE(observer.Observe(second));
    const VkBuffer ordering = MakeVulkanHandle<VkBuffer>(0x103U);
    ASSERT_TRUE(observer.Observe(ordering));
    g_observerTestObserver = &observer;
    ObserverTestPointerReset observerPointerReset;
    destroyBuffer(device, ordering, nullptr);
    EXPECT_EQ(observer.GetDestroyCount(ordering), 1U);
    EXPECT_TRUE(g_observerTestOriginalSawUnrecordedBuffer.load());

    constexpr std::size_t workerCount = 8U;
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (std::size_t index = 0; index < workerCount; ++index) {
        const VkBuffer buffer = index % 2U == 0U ? first : second;
        workers.emplace_back([destroyBuffer, device, buffer] { destroyBuffer(device, buffer, nullptr); });
    }
    for (std::thread& worker: workers) {
        worker.join();
    }

    EXPECT_EQ(observer.GetDestroyCount(first), workerCount / 2U);
    EXPECT_EQ(observer.GetDestroyCount(second), workerCount / 2U);
    EXPECT_EQ(g_observerTestDestroyCalls.load(), workerCount + 1U);
    EXPECT_FALSE(observer.HasFailure());

    destroyBuffer(device, first, nullptr);
    EXPECT_EQ(observer.GetDestroyCount(first), workerCount / 2U + 1U);
    EXPECT_EQ(g_observerTestDestroyCalls.load(), workerCount + 2U);

    destroyBuffer(wrongDevice, first, nullptr);
    EXPECT_TRUE(observer.HasFailure());
    EXPECT_EQ(observer.GetDestroyCount(first), workerCount / 2U + 1U);
    EXPECT_EQ(g_observerTestDestroyCalls.load(), workerCount + 3U);

    VulkanBufferDestructionObserver invalidObserver;
    {
        ScopedVulkanDeviceFunctionResolver invalidScope{invalidObserver, nullptr};
        EXPECT_EQ(ScopedVulkanDeviceFunctionResolver::GetResolver(), vkGetDeviceProcAddr);
    }
    EXPECT_TRUE(invalidObserver.HasFailure());
    EXPECT_EQ(ScopedVulkanDeviceFunctionResolver::GetResolver(), vkGetDeviceProcAddr);
    EXPECT_EQ(ScopedVulkanDeviceFunctionResolver::GetDestroyBuffer(device), nullptr);
    EXPECT_EQ(vkGetDeviceProcAddr, globalResolver);
    EXPECT_EQ(vkDestroyBuffer, globalDestroyBuffer);
}

struct ObserverTeardownGate {
    std::mutex Mutex;
    std::condition_variable Condition;
    bool Entered = false;
    bool Released = false;
};

ObserverTeardownGate* g_observerTeardownGate = nullptr;
std::atomic_size_t g_observerTeardownDestroyCalls{0};

struct ObserverTeardownGateRegistration {
    explicit ObserverTeardownGateRegistration(ObserverTeardownGate& gate) {
        g_observerTeardownGate = &gate;
    }

    ~ObserverTeardownGateRegistration() {
        g_observerTeardownGate = nullptr;
    }
};

VKAPI_ATTR void VKAPI_CALL ObserverTestBlockingDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {
    ++g_observerTeardownDestroyCalls;
    ObserverTeardownGate* gate = g_observerTeardownGate;
    if (gate == nullptr) {
        return;
    }

    std::unique_lock lock{gate->Mutex};
    gate->Entered = true;
    gate->Condition.notify_all();
    gate->Condition.wait_for(lock, std::chrono::seconds{5}, [&] { return gate->Released; });
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ObserverTestBlockingResolver(VkDevice device, const char* name) {
    if (device == VK_NULL_HANDLE || name == nullptr) {
        return nullptr;
    }
    if (std::string_view{name} == "vkDestroyBuffer") {
        return reinterpret_cast<PFN_vkVoidFunction>(ObserverTestBlockingDestroyBuffer);
    }
    return reinterpret_cast<PFN_vkVoidFunction>(ObserverTestOtherFunction);
}

TEST(VulkanMemoryAllocator, ObserverCallbackStateSurvivesConcurrentTeardown) {
    using NVulkan::NInternal::ScopedVulkanDeviceFunctionResolver;
    using NVulkan::NInternal::VulkanBufferDestructionObserver;

    g_observerTeardownDestroyCalls = 0;
    ObserverTeardownGate gate;
    auto observer = std::make_unique<VulkanBufferDestructionObserver>();
    const VkDevice device = MakeVulkanHandle<VkDevice>(3U);
    const VkBuffer buffer = MakeVulkanHandle<VkBuffer>(0x104U);
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    {
        ScopedVulkanDeviceFunctionResolver scope{*observer, ObserverTestBlockingResolver};
        destroyBuffer = ScopedVulkanDeviceFunctionResolver::GetDestroyBuffer(device);
    }

    ASSERT_NE(destroyBuffer, nullptr);
    ASSERT_TRUE(observer->IsRegistered());
    ASSERT_TRUE(observer->Observe(buffer));
    ObserverTeardownGateRegistration gateRegistration{gate};
    std::jthread worker{[destroyBuffer, device, buffer] { destroyBuffer(device, buffer, nullptr); }};
    bool callbackEntered = false;
    {
        std::unique_lock lock{gate.Mutex};
        callbackEntered = gate.Condition.wait_for(lock, std::chrono::seconds{5}, [&] { return gate.Entered; });
    }

    if (callbackEntered) {
        observer.reset();
    }
    {
        std::scoped_lock lock{gate.Mutex};
        gate.Released = true;
    }
    gate.Condition.notify_all();
    worker.join();
    if (!callbackEntered) {
        observer.reset();
    }

    EXPECT_TRUE(callbackEntered);
    EXPECT_EQ(g_observerTeardownDestroyCalls.load(), 1U);
}

class SubmissionProbe final {
public:
    enum class Attachment {
        Eager,
        AfterDeviceCreation
    };

    explicit SubmissionProbe(Attachment attachment = Attachment::Eager)
        : m_deferred(attachment == Attachment::AfterDeviceCreation) {
        if (m_deferred) {
            return;
        }
        m_active = this;
        vkGetSemaphoreCounterValue = ReadCounter;
        m_createSemaphore = vkCreateSemaphore;
        vkCreateSemaphore = CreateSemaphore;
        vkQueueSubmit2 = Submit;
        vkCmdBindVertexBuffers = BindVertex;
        vkDestroyBuffer = DestroyBuffer;
        vkCmdBindDescriptorSets = BindDescriptor;
        vkFreeDescriptorSets = FreeDescriptors;
        vkBeginCommandBuffer = BeginCommands;
        vkCmdExecuteCommands = ExecuteCommands;
        vkCmdDrawIndexed = DrawIndexed;
        vkQueuePresentKHR = Present;
        vkDeviceWaitIdle = Drain;
        vkCreateImageView = CreateImageView;
        vkUpdateDescriptorSets = UpdateDescriptors;
    }

    ~SubmissionProbe() {
        if (m_deferred) {
            Detach();
            return;
        }
        if (m_gate != VK_NULL_HANDLE && m_gatedValue == 0) {
            vkDestroySemaphore(Device, m_gate, nullptr);
            m_gate = VK_NULL_HANDLE;
        }
        if (m_gate != VK_NULL_HANDLE && m_drainOnDestruction) {
            WaitIdle();
            PresentDrainedFrames();
        }
        if (m_queries != VK_NULL_HANDLE) {
            WaitIdle();
            vkDestroyQueryPool(Device, m_queries, nullptr);
        }
        vkGetSemaphoreCounterValue = m_readCounter;
        vkCreateSemaphore = m_createSemaphore;
        vkQueueSubmit2 = m_submit;
        vkCmdBindVertexBuffers = m_bindVertex;
        vkDestroyBuffer = m_destroyBuffer;
        vkCmdBindDescriptorSets = m_bindDescriptor;
        vkFreeDescriptorSets = m_freeDescriptors;
        vkBeginCommandBuffer = m_begin;
        vkCmdExecuteCommands = m_execute;
        vkCmdDrawIndexed = m_draw;
        vkQueuePresentKHR = m_present;
        vkDeviceWaitIdle = m_waitIdle;
        vkCreateImageView = m_createView;
        vkUpdateDescriptorSets = m_updateDescriptors;
        m_active = nullptr;
    }

    [[nodiscard]] bool AttachAfterDeviceCreation(const NVulkan::NInternal::VulkanBufferDestructionObserver& observer) {
        if (!m_deferred || m_attached || m_active != nullptr || !observer.IsRegistered()) {
            return false;
        }

        const auto readCounter = vkGetSemaphoreCounterValue;
        const auto createSemaphore = vkCreateSemaphore;
        const auto submit = vkQueueSubmit2;
        const auto bindVertex = vkCmdBindVertexBuffers;
        const auto destroyBuffer = vkDestroyBuffer;
        const auto bindDescriptor = vkCmdBindDescriptorSets;
        const auto freeDescriptors = vkFreeDescriptorSets;
        const auto begin = vkBeginCommandBuffer;
        const auto execute = vkCmdExecuteCommands;
        const auto draw = vkCmdDrawIndexed;
        const auto present = vkQueuePresentKHR;
        const auto waitIdle = vkDeviceWaitIdle;
        const auto createView = vkCreateImageView;
        const auto updateDescriptors = vkUpdateDescriptorSets;
        if (readCounter == nullptr || readCounter == ReadCounter || createSemaphore == nullptr ||
            createSemaphore == CreateSemaphore || submit == nullptr || submit == Submit || bindVertex == nullptr ||
            bindVertex == BindVertex || destroyBuffer == nullptr || destroyBuffer == DestroyBuffer ||
            bindDescriptor == nullptr || bindDescriptor == BindDescriptor || freeDescriptors == nullptr ||
            freeDescriptors == FreeDescriptors || begin == nullptr || begin == BeginCommands || execute == nullptr ||
            execute == ExecuteCommands || draw == nullptr || draw == DrawIndexed || present == nullptr ||
            present == Present || waitIdle == nullptr || waitIdle == Drain || createView == nullptr ||
            createView == CreateImageView || updateDescriptors == nullptr || updateDescriptors == UpdateDescriptors) {
            return false;
        }

        m_readCounter = readCounter;
        m_createSemaphore = createSemaphore;
        m_submit = submit;
        m_bindVertex = bindVertex;
        m_destroyBuffer = destroyBuffer;
        m_bindDescriptor = bindDescriptor;
        m_freeDescriptors = freeDescriptors;
        m_begin = begin;
        m_execute = execute;
        m_draw = draw;
        m_present = present;
        m_waitIdle = waitIdle;
        m_createView = createView;
        m_updateDescriptors = updateDescriptors;

        m_active = this;
        vkGetSemaphoreCounterValue = ReadCounter;
        vkCreateSemaphore = CreateSemaphore;
        vkQueueSubmit2 = Submit;
        vkCmdBindVertexBuffers = BindVertex;
        vkDestroyBuffer = DestroyBuffer;
        vkCmdBindDescriptorSets = BindDescriptor;
        vkFreeDescriptorSets = FreeDescriptors;
        vkBeginCommandBuffer = BeginCommands;
        vkCmdExecuteCommands = ExecuteCommands;
        vkCmdDrawIndexed = DrawIndexed;
        vkQueuePresentKHR = Present;
        vkDeviceWaitIdle = Drain;
        vkCreateImageView = CreateImageView;
        vkUpdateDescriptorSets = UpdateDescriptors;
        m_attached = true;
        return true;
    }

    void Detach() {
        if (!m_deferred || !m_attached) {
            return;
        }
        if (m_gate != VK_NULL_HANDLE || !m_deferredPresents.empty() ||
            (!m_idleConfirmed && !m_deviceLost &&
             (Device != VK_NULL_HANDLE || FrameSubmissions != 0 || !UploadTimelines.empty()))) {
            ADD_FAILURE() << "SubmissionProbe detach without confirmed native drain or device loss";
            std::abort();
        }
        if (m_queries != VK_NULL_HANDLE) {
            if (Device != VK_NULL_HANDLE) {
                if (!m_deviceLost) {
                    WaitIdle();
                }
                vkDestroyQueryPool(Device, m_queries, nullptr);
            } else {
                ADD_FAILURE() << "SubmissionProbe query pool has no callback-provided device";
            }
            m_queries = VK_NULL_HANDLE;
        }
        if (m_active != this) {
            ADD_FAILURE() << "SubmissionProbe active instance changed before detach";
        }
#define RESTORE_PROBE_SLOT(slot, wrapper, original)                                                                    \
    if (slot == wrapper) {                                                                                             \
        slot = original;                                                                                               \
    } else {                                                                                                           \
        ADD_FAILURE() << "SubmissionProbe dispatch replaced before detach: " #slot;                                    \
    }
        RESTORE_PROBE_SLOT(vkGetSemaphoreCounterValue, ReadCounter, m_readCounter);
        RESTORE_PROBE_SLOT(vkCreateSemaphore, CreateSemaphore, m_createSemaphore);
        RESTORE_PROBE_SLOT(vkQueueSubmit2, Submit, m_submit);
        RESTORE_PROBE_SLOT(vkCmdBindVertexBuffers, BindVertex, m_bindVertex);
        RESTORE_PROBE_SLOT(vkDestroyBuffer, DestroyBuffer, m_destroyBuffer);
        RESTORE_PROBE_SLOT(vkCmdBindDescriptorSets, BindDescriptor, m_bindDescriptor);
        RESTORE_PROBE_SLOT(vkFreeDescriptorSets, FreeDescriptors, m_freeDescriptors);
        RESTORE_PROBE_SLOT(vkBeginCommandBuffer, BeginCommands, m_begin);
        RESTORE_PROBE_SLOT(vkCmdExecuteCommands, ExecuteCommands, m_execute);
        RESTORE_PROBE_SLOT(vkCmdDrawIndexed, DrawIndexed, m_draw);
        RESTORE_PROBE_SLOT(vkQueuePresentKHR, Present, m_present);
        RESTORE_PROBE_SLOT(vkDeviceWaitIdle, Drain, m_waitIdle);
        RESTORE_PROBE_SLOT(vkCreateImageView, CreateImageView, m_createView);
        RESTORE_PROBE_SLOT(vkUpdateDescriptorSets, UpdateDescriptors, m_updateDescriptors);
#undef RESTORE_PROBE_SLOT
        if (m_active == this) {
            m_active = nullptr;
        }
        m_attached = false;
    }

    [[nodiscard]] bool IsDeviceLost() const noexcept {
        return m_deviceLost;
    }

    void ConfirmIdle(VkResult result) {
        if (result == VK_SUCCESS) {
            m_idleConfirmed = true;
        } else if (result == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
        } else {
            ADD_FAILURE() << "SubmissionProbe native idle could not be confirmed: " << result;
            std::abort();
        }
    }

    void AbandonAfterDeviceLoss() {
        if (!m_deviceLost) {
            ADD_FAILURE() << "SubmissionProbe cannot abandon live native work";
            std::abort();
        }
        if (m_gate != VK_NULL_HANDLE) {
            vkDestroySemaphore(Device, m_gate, nullptr);
            m_gate = VK_NULL_HANDLE;
            m_gateSignaled = false;
            m_gatedTimeline = VK_NULL_HANDLE;
            m_gatedValue = 0;
        }
        m_deferredPresents.clear();
    }

    void WaitIdle() const {
        ASSERT_NE(Device, VK_NULL_HANDLE);
        ASSERT_EQ(vkDeviceWaitIdle(Device), VK_SUCCESS);
    }

    void StartDepthQueries() {
        ASSERT_NE(Device, VK_NULL_HANDLE);
        VkQueryPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = 2;
        ASSERT_EQ(vkCreateQueryPool(Device, &info, nullptr, &m_queries), VK_SUCCESS);
    }

    [[nodiscard]] std::array<std::uint64_t, 2> FinishDepthQueries() {
        WaitIdle();
        std::array<std::uint64_t, 2> samples{};
        if (m_queryIndex == samples.size()) {
            EXPECT_EQ(vkGetQueryPoolResults(Device,
                                            m_queries,
                                            0,
                                            2,
                                            sizeof(samples),
                                            samples.data(),
                                            sizeof(samples[0]),
                                            VK_QUERY_RESULT_64_BIT),
                      VK_SUCCESS);
        }
        EXPECT_EQ(m_queryIndex, samples.size());
        vkDestroyQueryPool(Device, m_queries, nullptr);
        m_queries = VK_NULL_HANDLE;
        return samples;
    }

    void GateNextFrame(bool drainOnDestruction = false) {
        m_drainOnDestruction = drainOnDestruction;
        ASSERT_EQ(m_gate, VK_NULL_HANDLE);
        m_gatedValue = 0;
        m_gatedTimeline = VK_NULL_HANDLE;
        m_gatedVertexBuffer = VK_NULL_HANDLE;
        m_gateSignaled = false;
        FreedGatedBufferBeforeCompletion = false;
        const VkSemaphoreTypeCreateInfo timeline{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                                 .pNext = nullptr,
                                                 .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                                 .initialValue = 0};
        const VkSemaphoreCreateInfo info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                         .pNext = &timeline,
                                         .flags = 0};
        ASSERT_NE(Device, VK_NULL_HANDLE);
        ASSERT_EQ(vkCreateSemaphore(Device, &info, nullptr, &m_gate), VK_SUCCESS);
    }

    [[nodiscard]] bool HasGate() const noexcept {
        return m_gate != VK_NULL_HANDLE;
    }

    [[nodiscard]] VkBuffer GetGatedVertexBuffer() const noexcept {
        return m_gatedVertexBuffer;
    }

    [[nodiscard]] bool IsGatedCompletionPending() const {
        if (m_gatedTimeline == VK_NULL_HANDLE || m_gatedValue == 0) {
            return false;
        }
        std::uint64_t value = 0;
        EXPECT_EQ(m_readCounter(Device, m_gatedTimeline, &value), VK_SUCCESS);
        return value < m_gatedValue;
    }

    [[nodiscard]] bool ReleaseGateAndWait(std::chrono::nanoseconds timeout) {
        if (m_gate == VK_NULL_HANDLE) {
            return true;
        }
        if (!m_gateSignaled) {
            const VkSemaphoreSignalInfo signal{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                               .pNext = nullptr,
                                               .semaphore = m_gate,
                                               .value = 1};
            const VkResult signaled = vkSignalSemaphore(Device, &signal);
            if (signaled != VK_SUCCESS) {
                m_deviceLost = signaled == VK_ERROR_DEVICE_LOST;
                return false;
            }
            m_gateSignaled = true;
        }
        if (m_gatedTimeline == VK_NULL_HANDLE) {
            vkDestroySemaphore(Device, m_gate, nullptr);
            m_gate = VK_NULL_HANDLE;
            m_gateSignaled = false;
            return true;
        }
        const VkSemaphoreWaitInfo wait{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                       .pNext = nullptr,
                                       .flags = 0,
                                       .semaphoreCount = 1,
                                       .pSemaphores = &m_gatedTimeline,
                                       .pValues = &m_gatedValue};
        const VkResult result = vkWaitSemaphores(Device, &wait, static_cast<std::uint64_t>(timeout.count()));
        if (result != VK_SUCCESS) {
            m_deviceLost = result == VK_ERROR_DEVICE_LOST;
            return false;
        }
        vkDestroySemaphore(Device, m_gate, nullptr);
        m_gate = VK_NULL_HANDLE;
        m_gateSignaled = false;
        m_gatedTimeline = VK_NULL_HANDLE;
        m_gatedValue = 0;
        return true;
    }

    void PresentDrainedFrames() {
        ASSERT_EQ(m_gate, VK_NULL_HANDLE);
        for (const DeferredPresent& deferred: m_deferredPresents) {
            const VkPresentInfoKHR present{.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                                           .pNext = nullptr,
                                           .waitSemaphoreCount = 1,
                                           .pWaitSemaphores = &deferred.Ready,
                                           .swapchainCount = 1,
                                           .pSwapchains = &deferred.Swapchain,
                                           .pImageIndices = &deferred.ImageIndex,
                                           .pResults = nullptr};
            const VkResult result = m_present(deferred.Queue, &present);
            EXPECT_TRUE(result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR);
        }
        m_deferredPresents.clear();
    }

    [[nodiscard]] bool IsFramePending() const {
        std::uint64_t value = 0;
        EXPECT_EQ(m_readCounter(Device, FrameTimeline, &value), VK_SUCCESS);
        return value < m_gatedValue;
    }

    VkDevice Device = VK_NULL_HANDLE;
    VkSemaphore FrameTimeline = VK_NULL_HANDLE;
    std::uint64_t FrameLimit = std::numeric_limits<std::uint64_t>::max();
    bool DelayUploads = false;
    bool LoseDevice = false;
    std::vector<VkBuffer> VertexBuffers;
    std::vector<VkBuffer> FreedBuffers;
    std::vector<VkDescriptorSet> Sets;
    std::vector<VkDescriptorSet> FreedSets;
    std::vector<std::uint32_t> IndexCounts;
    std::vector<VkSemaphore> UploadTimelines;
    std::vector<VkImageView> ImageViews;
    std::vector<std::pair<VkDescriptorSet, VkImageView>> DescriptorImages;
    std::atomic_size_t SecondaryBegins{0};
    bool RequireConcurrentSecondaries = false;
    bool OverlappedSecondaries = false;
    std::size_t ExecutedSecondaries = 0;
    std::size_t DrainedPendingFrames = 0;
    std::size_t DeviceIdleCalls = 0;
    std::size_t FrameSubmissions = 0;
    bool FreedBeforeDrain = false;
    bool FreedGatedBufferBeforeCompletion = false;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL ReadCounter(VkDevice device, VkSemaphore semaphore, std::uint64_t* value) {
        m_active->Device = device;
        const VkResult result = m_active->m_readCounter(device, semaphore, value);
        if (result == VK_SUCCESS) {
            if (semaphore == m_active->FrameTimeline) {
                *value = std::min(*value, m_active->FrameLimit);
            } else if (m_active->DelayUploads) {
                *value = 0;
            }
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue,
                                                 std::uint32_t count,
                                                 const VkSubmitInfo2* submits,
                                                 VkFence fence) {
        bool shouldGate = false;
        for (std::uint32_t index = 0; index < count; ++index) {
            const VkSubmitInfo2& submit = submits[index];
            for (std::uint32_t signal = 0; signal < submit.signalSemaphoreInfoCount; ++signal) {
                const VkSemaphoreSubmitInfo& signalInfo = submit.pSignalSemaphoreInfos[signal];
                if (signalInfo.value == 0) {
                    continue;
                }
                if (submit.waitSemaphoreInfoCount == 0) {
                    m_active->UploadTimelines.push_back(signalInfo.semaphore);
                } else {
                    ++m_active->FrameSubmissions;
                    m_active->FrameTimeline = signalInfo.semaphore;
                    if (m_active->m_gate != VK_NULL_HANDLE && m_active->m_gatedValue == 0) {
                        shouldGate = true;
                        m_active->m_gatedTimeline = signalInfo.semaphore;
                        m_active->m_gatedValue = signalInfo.value;
                    }
                }
            }
            if (submit.waitSemaphoreInfoCount == 0) {
                continue;
            }
            if (m_active->LoseDevice) {
                return VK_ERROR_DEVICE_LOST;
            }
        }
        if (!shouldGate) {
            return m_active->m_submit(queue, count, submits, fence);
        }
        EXPECT_EQ(count, 1U);
        VkSubmitInfo2 gated = submits[0];
        std::vector<VkSemaphoreSubmitInfo> waits(gated.pWaitSemaphoreInfos,
                                                 gated.pWaitSemaphoreInfos + gated.waitSemaphoreInfoCount);
        waits.push_back({.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                         .pNext = nullptr,
                         .semaphore = m_active->m_gate,
                         .value = 1,
                         .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         .deviceIndex = 0});
        gated.waitSemaphoreInfoCount = static_cast<std::uint32_t>(waits.size());
        gated.pWaitSemaphoreInfos = waits.data();
        return m_active->m_submit(queue, 1, &gated, fence);
    }

    static VKAPI_ATTR void VKAPI_CALL BindVertex(VkCommandBuffer command,
                                                 std::uint32_t first,
                                                 std::uint32_t count,
                                                 const VkBuffer* buffers,
                                                 const VkDeviceSize* offsets) {
        {
            const std::scoped_lock lock{m_active->m_recordingMutex};
            m_active->VertexBuffers.push_back(buffers[0]);
            if (m_active->m_gate != VK_NULL_HANDLE && m_active->m_gatedValue == 0) {
                m_active->m_gatedVertexBuffer = buffers[0];
            }
        }
        m_active->m_bindVertex(command, first, count, buffers, offsets);
    }

    static VKAPI_ATTR void VKAPI_CALL DestroyBuffer(VkDevice device,
                                                    VkBuffer buffer,
                                                    const VkAllocationCallbacks* allocator) {
        {
            const std::scoped_lock lock{m_active->m_recordingMutex};
            m_active->FreedBuffers.push_back(buffer);
            if (m_active->m_gate != VK_NULL_HANDLE && buffer == m_active->m_gatedVertexBuffer) {
                m_active->FreedGatedBufferBeforeCompletion = true;
            }
        }
        m_active->m_destroyBuffer(device, buffer, allocator);
    }

    static VKAPI_ATTR void VKAPI_CALL BindDescriptor(VkCommandBuffer command,
                                                     VkPipelineBindPoint binding,
                                                     VkPipelineLayout layout,
                                                     std::uint32_t first,
                                                     std::uint32_t count,
                                                     const VkDescriptorSet* sets,
                                                     std::uint32_t offsetCount,
                                                     const std::uint32_t* offsets) {
        {
            const std::scoped_lock lock{m_active->m_recordingMutex};
            m_active->Sets.push_back(sets[0]);
        }
        m_active->m_bindDescriptor(command, binding, layout, first, count, sets, offsetCount, offsets);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL FreeDescriptors(VkDevice device,
                                                          VkDescriptorPool pool,
                                                          std::uint32_t count,
                                                          const VkDescriptorSet* sets) {
        if (m_active->m_gate != VK_NULL_HANDLE) {
            m_active->FreedBeforeDrain = true;
        }
        m_active->FreedSets.insert(m_active->FreedSets.end(), sets, sets + count);
        return m_active->m_freeDescriptors(device, pool, count, sets);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL BeginCommands(VkCommandBuffer command, const VkCommandBufferBeginInfo* info) {
        const VkResult result = m_active->m_begin(command, info);
        if (result == VK_SUCCESS && m_active->m_queries != VK_NULL_HANDLE) {
            m_active->m_queryIndex = 0;
            vkCmdResetQueryPool(command, m_active->m_queries, 0, 2);
        }
        if (result == VK_SUCCESS && (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0) {
            EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
            ++m_active->SecondaryBegins;
            if (m_active->RequireConcurrentSecondaries) {
                m_active->RendezvousSecondary();
            }
        }
        return result;
    }

    void RendezvousSecondary() {
        std::unique_lock lock{m_recordingMutex};
        if (m_secondaryArrivals == 2) {
            return;
        }
        ++m_secondaryArrivals;
        if (m_secondaryArrivals == 2) {
            m_secondaryReady.notify_one();
            return;
        }
        // The first worker is already inside native secondary recording. It
        // cannot continue until a second worker has begun another command buffer.
        OverlappedSecondaries =
                m_secondaryReady.wait_for(lock, std::chrono::seconds{5}, [this] { return m_secondaryArrivals == 2; });
        EXPECT_TRUE(OverlappedSecondaries);
    }

    static VKAPI_ATTR void VKAPI_CALL ExecuteCommands(VkCommandBuffer command,
                                                      std::uint32_t count,
                                                      const VkCommandBuffer* commands) {
        m_active->ExecutedSecondaries += count;
        m_active->m_execute(command, count, commands);
    }

    static VKAPI_ATTR void VKAPI_CALL DrawIndexed(VkCommandBuffer command,
                                                  std::uint32_t count,
                                                  std::uint32_t instances,
                                                  std::uint32_t first,
                                                  std::int32_t offset,
                                                  std::uint32_t firstInstance) {
        {
            const std::scoped_lock lock{m_active->m_recordingMutex};
            m_active->IndexCounts.push_back(count);
        }
        if (m_active->m_queries != VK_NULL_HANDLE && m_active->m_queryIndex < 2) {
            const std::uint32_t query = m_active->m_queryIndex++;
            vkCmdBeginQuery(command, m_active->m_queries, query, 0);
            m_active->m_draw(command, count, instances, first, offset, firstInstance);
            vkCmdEndQuery(command, m_active->m_queries, query);
            return;
        }
        m_active->m_draw(command, count, instances, first, offset, firstInstance);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Present(VkQueue queue, const VkPresentInfoKHR* info) {
        if (m_active->m_gate != VK_NULL_HANDLE) {
            // A real present can block in the driver before the test can open
            // the gate. Save the WSI call for after drain or swapchain teardown.
            EXPECT_EQ(info->waitSemaphoreCount, 1U);
            EXPECT_EQ(info->swapchainCount, 1U);
            m_active->m_deferredPresents.push_back(
                    {queue, info->pWaitSemaphores[0], info->pSwapchains[0], info->pImageIndices[0]});
            return VK_SUCCESS;
        }
        return m_active->m_present(queue, info);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CreateSemaphore(VkDevice device,
                                                          const VkSemaphoreCreateInfo* info,
                                                          const VkAllocationCallbacks* callbacks,
                                                          VkSemaphore* semaphore) {
        m_active->Device = device;
        return m_active->m_createSemaphore(device, info, callbacks, semaphore);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice device,
                                                          const VkImageViewCreateInfo* info,
                                                          const VkAllocationCallbacks* callbacks,
                                                          VkImageView* view) {
        const VkResult result = m_active->m_createView(device, info, callbacks, view);
        if (result == VK_SUCCESS) {
            m_active->ImageViews.push_back(*view);
        }
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL UpdateDescriptors(VkDevice device,
                                                        std::uint32_t writeCount,
                                                        const VkWriteDescriptorSet* writes,
                                                        std::uint32_t copyCount,
                                                        const VkCopyDescriptorSet* copies) {
        for (std::uint32_t index = 0; index < writeCount; ++index) {
            const VkWriteDescriptorSet& write = writes[index];
            if (write.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                m_active->DescriptorImages.emplace_back(write.dstSet, write.pImageInfo[0].imageView);
            }
        }
        m_active->m_updateDescriptors(device, writeCount, writes, copyCount, copies);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Drain(VkDevice device) {
        ++m_active->DeviceIdleCalls;
        if (m_active->m_gate == VK_NULL_HANDLE) {
            return m_active->m_waitIdle(device);
        }
        EXPECT_TRUE(m_active->IsFramePending());
        if (!m_active->m_gateSignaled) {
            const VkSemaphoreSignalInfo signal{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                               .pNext = nullptr,
                                               .semaphore = m_active->m_gate,
                                               .value = 1};
            EXPECT_EQ(vkSignalSemaphore(device, &signal), VK_SUCCESS);
            m_active->m_gateSignaled = true;
        }
        const VkResult result = m_active->m_waitIdle(device);
        EXPECT_EQ(result, VK_SUCCESS);
        EXPECT_FALSE(m_active->IsFramePending());
        vkDestroySemaphore(device, m_active->m_gate, nullptr);
        m_active->m_gate = VK_NULL_HANDLE;
        m_active->m_gatedTimeline = VK_NULL_HANDLE;
        m_active->m_gatedValue = 0;
        m_active->m_gateSignaled = false;
        ++m_active->DrainedPendingFrames;
        return result;
    }

private:
    struct DeferredPresent {
        VkQueue Queue;
        VkSemaphore Ready;
        VkSwapchainKHR Swapchain;
        std::uint32_t ImageIndex;
    };

    inline static SubmissionProbe* m_active = nullptr;
    bool m_deferred = false;
    bool m_attached = false;
    bool m_idleConfirmed = false;
    bool m_deviceLost = false;
    PFN_vkGetSemaphoreCounterValue m_readCounter = m_deferred ? nullptr : vkGetSemaphoreCounterValue;
    PFN_vkCreateSemaphore m_createSemaphore = nullptr;
    PFN_vkQueueSubmit2 m_submit = m_deferred ? nullptr : vkQueueSubmit2;
    PFN_vkCmdBindVertexBuffers m_bindVertex = m_deferred ? nullptr : vkCmdBindVertexBuffers;
    PFN_vkDestroyBuffer m_destroyBuffer = m_deferred ? nullptr : vkDestroyBuffer;
    PFN_vkCmdBindDescriptorSets m_bindDescriptor = m_deferred ? nullptr : vkCmdBindDescriptorSets;
    PFN_vkFreeDescriptorSets m_freeDescriptors = m_deferred ? nullptr : vkFreeDescriptorSets;
    PFN_vkBeginCommandBuffer m_begin = m_deferred ? nullptr : vkBeginCommandBuffer;
    PFN_vkCmdExecuteCommands m_execute = m_deferred ? nullptr : vkCmdExecuteCommands;
    PFN_vkCmdDrawIndexed m_draw = m_deferred ? nullptr : vkCmdDrawIndexed;
    PFN_vkQueuePresentKHR m_present = m_deferred ? nullptr : vkQueuePresentKHR;
    PFN_vkDeviceWaitIdle m_waitIdle = m_deferred ? nullptr : vkDeviceWaitIdle;
    PFN_vkCreateImageView m_createView = m_deferred ? nullptr : vkCreateImageView;
    PFN_vkUpdateDescriptorSets m_updateDescriptors = m_deferred ? nullptr : vkUpdateDescriptorSets;
    std::mutex m_recordingMutex;
    std::condition_variable m_secondaryReady;
    std::size_t m_secondaryArrivals = 0;
    std::vector<DeferredPresent> m_deferredPresents;
    VkQueryPool m_queries = VK_NULL_HANDLE;
    std::uint32_t m_queryIndex = 0;
    VkSemaphore m_gate = VK_NULL_HANDLE;
    VkSemaphore m_gatedTimeline = VK_NULL_HANDLE;
    VkBuffer m_gatedVertexBuffer = VK_NULL_HANDLE;
    std::uint64_t m_gatedValue = 0;
    bool m_gateSignaled = false;
    bool m_drainOnDestruction = false;
};

NEcs::Entity AddObject(NEcs::World& world, const NTextured::Scene& shared) {
    const NEcs::Entity entity = world.CreateEntity();
    world.AddComponent<NRenderer::TransformComponent>(entity);
    world.AddComponent<NRenderer::RenderableComponent>(entity,
                                                       NRenderer::RenderableComponent{shared.Mesh, shared.Material});
    return entity;
}

template<typename T>
void Unload(NResources::ResourceManager& resources, NResources::ResourceHandle<T> handle) {
    resources.RequestUnload(handle);
    resources.CompleteUnload(handle);
}

class SceneFrames final {
public:
    const NRenderer::RenderWorld& Capture(const NEcs::World& world, const NResources::ResourceManager& resources) {
        m_frame = m_frames.TryAcquireFrame().value();
        m_frames.ArmFrame(m_frame);
        m_frames.BeginUpdate(m_frame);
        m_frames.EndUpdate(m_frame);
        m_frames.SignalDraw(m_frame);
        m_frames.BeginFinalize(m_frame);
        return NRenderer::NInternal::ExtractRenderWorld(world, resources, m_frames.GetFrameStorage(m_frame));
    }

    void Release() {
        // Presentation retains the selected resources independently once it accepts a submission.
        m_frames.AbortFrame(m_frame);
    }

private:
    NEngine::NController::FrameScheduler m_frames{NEngine::EngineConfig{.MaxActiveFrames = 3}};
    NEngine::NController::FrameHandle m_frame;
};

NRenderer::CompiledGraph BuildColor(const NRenderer::RenderWorld& world,
                                    const std::shared_ptr<const NRenderer::SwapchainGraphTarget>& target,
                                    bool addFormatVariant) {
    NRenderer::RenderGraphBuilder builder{world.GetFrame()};
    const NRenderer::GraphResourceId output = builder.ImportSwapchain(target, NRenderer::EResourceUsage::UNDEFINED);
    const auto addPass = [&](NRenderer::GraphResourceId resource) {
        NRenderer::GraphicsPassDescription pass;
        pass.HasSideEffects = true;
        pass.Writes = {{resource, NRenderer::EResourceUsage::COLOR_ATTACHMENT_WRITE}};
        pass.ColorAttachments = {{.Resource = resource}};
        for (const NRenderer::RenderObject& object: world.GetObjects()) {
            pass.DrawCommands.push_back({.ViewId = {},
                                         .ObjectId = object.Id,
                                         .WorldTransform = object.WorldTransform,
                                         .Mesh = object.Mesh.GetResource(),
                                         .MeshVersion = object.Mesh.GetVersion(),
                                         .Material = object.Material.GetResource(),
                                         .MaterialVersion = object.Material.GetVersion()});
        }
        (void)builder.AddGraphicsPass(std::move(pass));
    };
    if (addFormatVariant) {
        const NRenderer::GraphImageDescription& swapchain = target->GetDescription();
        addPass(builder.CreateTransientImage({
                .Extent = swapchain.Extent,
                .Format = swapchain.Format == NGraphics::EPixelFormat::RGBA8_UNORM
                                ? NGraphics::EPixelFormat::BGRA8_UNORM
                                : NGraphics::EPixelFormat::RGBA8_UNORM,
                .Samples = swapchain.Samples,
                .Usage = NGraphics::ImageUsage(NGraphics::EImageUsage::ColorAttachment),
        }));
    }
    addPass(output);
    return builder.Compile();
}

class AutomaticScene final {
public:
    AutomaticScene()
        : m_pipeline(Shared.Pipeline(NGraphics::EPixelFormat::RGBA8_UNORM)) {
        for (const NGraphics::Shader& shader: m_pipeline.Shaders) {
            m_shaders.push_back(shader.GetArtifactResource());
        }
        m_pipeline.Shaders.clear();
        AddObject(Other, Shared);
    }

    NRenderer::GraphPipelineProvider GetProvider() {
        return {
                .ResolveShaders = [this](const NResources::ResourceIdentity& identity)
                        -> std::optional<std::vector<NResources::ResourceHandle<NResources::ShaderArtifact>>> {
                    ++ProviderCalls;
                    EXPECT_FALSE(NCommon::TaskSystem::IsCurrentThreadWorker());
                    if (identity.GetKey() == "unavailable") {
                        return std::nullopt;
                    }
                    return m_shaders;
                },
                .Describe =
                        [this](const NResources::ResourceIdentity&,
                               NGraphics::EPixelFormat format,
                               NGraphics::ESampleCount samples,
                               std::span<const NRenderer::GraphShaderSnapshot> snapshots) {
                            if (ReplaceDuringDescribe) {
                                ReplaceDuringDescribe = false;
                                ReplaceShader();
                            }
                            NGraphics::GraphicsPipelineDescriptor result = m_pipeline;
                            result.ColorAttachmentFormats = {format};
                            result.Samples = samples;
                            for (const NRenderer::GraphShaderSnapshot& shader: snapshots) {
                                result.Shaders.emplace_back(Shared.Resources, shader.Lease.GetResource());
                            }
                            return result;
                        },
        };
    }

    NGraphics::GraphicsPipelineDescriptor GetExplicitPipeline(NGraphics::EPixelFormat format) {
        NGraphics::GraphicsPipelineDescriptor result = m_pipeline;
        result.ColorAttachmentFormats = {format};
        for (const auto handle: m_shaders) {
            result.Shaders.emplace_back(Shared.Resources, handle);
        }
        return result;
    }

    void ReplaceShader() {
        const auto handle = m_shaders.front();
        const auto old = Shared.Resources.Observe(handle);
        auto replacement =
                std::make_shared<NResources::ShaderArtifact>((*old.Lease)->GetStage(), (*old.Lease)->GetWords());
        OldShader = Shared.Resources.GetCpuResource(handle);
        Unload(Shared.Resources, handle);
        Shared.Resources.PublishReady(Shared.Resources.BeginLoading(handle), std::move(replacement));
    }

    NTextured::Scene Shared;
    NEcs::World Other;
    std::size_t ProviderCalls = 0;
    bool ReplaceDuringDescribe = false;
    std::weak_ptr<const NResources::ShaderArtifact> OldShader;

private:
    NGraphics::GraphicsPipelineDescriptor m_pipeline;
    std::vector<NResources::ResourceHandle<NResources::ShaderArtifact>> m_shaders;
};

NRenderer::GraphRenderResult Submit(NRenderer::GraphPresentation& presentation,
                                    const NRenderer::RenderWorld& world,
                                    AutomaticScene& scene,
                                    bool variant = false) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    for (;;) {
        auto result = presentation.Render(world, scene.Shared.Resources, scene.GetProvider(), [&](const auto& target) {
            return BuildColor(world, target, variant);
        });
        if (result.Submission.Failure) {
            std::rethrow_exception(result.Submission.Failure);
        }
        if (result.Submission.Completion.IsValid()) {
            return result;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("Timed out waiting for WSI frame admission");
        }
        std::this_thread::yield();
    }
}

TEST(GraphPresentation, AutomaticPreparationPinsVersionedDependenciesAcrossFramesAndScenes) {
    std::size_t validationErrors = 0;
    try {
        NWindow::WindowRuntime runtime;
        NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
        NRenderer::GraphPresentation presentation{window,
                                                  {.MaxActiveFrames = 3,
                                                   .RequireValidation = true,
                                                   .ValidationErrorHandler = [&](std::string_view message) {
                                                       ++validationErrors;
                                                       std::cerr << message << '\n';
                                                   }}};
        SubmissionProbe probe;
        AutomaticScene scene;
        SceneFrames frames;
        auto& shared = scene.Shared;
        auto& resources = shared.Resources;
        const auto materialVersion = resources.Observe(shared.Material).Lease->GetVersion();
        const auto imageIdentity = resources.GetIdentity(shared.Image);
        Unload(resources, shared.Image);
        resources.Forget(shared.Image);
        const auto submit = [&](const NEcs::World& world, bool variant = false) {
            auto result = Submit(presentation, frames.Capture(world, resources), scene, variant);
            frames.Release();
            EXPECT_EQ(resources.Observe(shared.Material).Lease->GetVersion(), materialVersion);
            return result;
        };

        const auto missing = submit(shared.World.GetWorld());
        ASSERT_EQ(missing.Diagnostics.size(), 1U);
        EXPECT_EQ(missing.Diagnostics.front().Status, EStatus::DEPENDENCY_UNAVAILABLE);
        EXPECT_EQ(missing.Diagnostics.front().Dependency.Identity, imageIdentity);
        EXPECT_EQ(missing.Diagnostics.front().Policy, NRenderer::EResourceReadinessPolicy::SKIP_OBJECT);
        EXPECT_TRUE(probe.Sets.empty());

        shared.Image = resources.Request<NResources::ImageData>(imageIdentity);
        resources.Fail(resources.BeginLoading(shared.Image), {NCommon::EError::IO_ERROR, "delayed image"});
        const auto failed = submit(shared.World.GetWorld());
        ASSERT_EQ(failed.Diagnostics.size(), 1U);
        EXPECT_EQ(failed.Diagnostics.front().Dependency.State, EResourceState::FAILED);
        ASSERT_TRUE(failed.Diagnostics.front().Dependency.Failure);
        EXPECT_EQ(failed.Diagnostics.front().Dependency.Failure->Message, "delayed image");

        const auto publishImage = [&](std::uint8_t value) {
            resources.PublishReady(
                    resources.BeginLoading(shared.Image),
                    std::make_shared<NResources::ImageData>(1,
                                                            1,
                                                            NResources::EImagePixelFormat::RGBA8,
                                                            std::vector<std::uint8_t>{value, 0, 0, 255}));
        };
        publishImage(255);
        probe.DelayUploads = true;
        const auto delayed = submit(shared.World.GetWorld());
        ASSERT_EQ(delayed.Diagnostics.size(), 1U);
        EXPECT_EQ(delayed.Diagnostics.front().Status, EStatus::UPLOAD_PENDING);
        EXPECT_TRUE(probe.Sets.empty());
        NCommon::TaskSystem tasks{1};
        std::atomic_bool workerProgress{false};
        const NCommon::TaskHandle progress = tasks.Submit([&](NCommon::TaskContext&) { workerProgress = true; });
        tasks.Wait(progress);
        EXPECT_TRUE(workerProgress);
        probe.WaitIdle();
        probe.DelayUploads = false;

        const auto first = submit(shared.World.GetWorld());
        ASSERT_TRUE(first.Diagnostics.empty());
        ASSERT_EQ(probe.Sets.size(), 1U);
        VkDescriptorSet original = probe.Sets.back();
        VkBuffer mesh = probe.VertexBuffers.back();
        probe.WaitIdle();
        probe.FrameLimit = first.Submission.Completion.GetValue() - 1;

        const auto second = submit(scene.Other);
        ASSERT_TRUE(second.Diagnostics.empty());
        EXPECT_EQ(probe.Sets.back(), original);
        EXPECT_EQ(probe.VertexBuffers.back(), mesh);

        std::weak_ptr<const NResources::ImageData> oldImage = resources.GetCpuResource(shared.Image);
        Unload(resources, shared.Image);
        publishImage(128);
        probe.DelayUploads = true;
        const auto replacementPending = submit(scene.Other);
        ASSERT_EQ(replacementPending.Diagnostics.size(), 1U);
        EXPECT_EQ(replacementPending.Diagnostics.front().Status, EStatus::UPLOAD_PENDING);
        EXPECT_EQ(probe.Sets.size(), 2U);
        EXPECT_FALSE(presentation.IsCompleted(second.Submission.Completion));
        EXPECT_FALSE(oldImage.expired());
        probe.WaitIdle();
        probe.DelayUploads = false;
        // Allow the ring to reuse the first slot while retaining the second frame's exact uses.
        probe.FrameLimit = first.Submission.Completion.GetValue();

        const auto replacement = submit(scene.Other);
        ASSERT_TRUE(replacement.Diagnostics.empty());
        EXPECT_NE(probe.Sets.back(), original);
        EXPECT_EQ(probe.VertexBuffers.back(), mesh);
        EXPECT_FALSE(oldImage.expired());
        EXPECT_FALSE(std::ranges::contains(probe.FreedSets, original));
        probe.WaitIdle();
        probe.FrameLimit = second.Submission.Completion.GetValue();
        VkDescriptorSet imageSet = probe.Sets.back();

        NGraphics::SamplerDescriptor changedSampler;
        changedSampler.MinFilter = NGraphics::ESamplerFilter::Nearest;
        Unload(resources, shared.Sampler);
        resources.PublishReady(resources.BeginLoading(shared.Sampler),
                               std::make_shared<NGraphics::SamplerDescriptor>(changedSampler));
        const auto withSampler = submit(shared.World.GetWorld());
        ASSERT_TRUE(withSampler.Diagnostics.empty());
        EXPECT_NE(probe.Sets.back(), imageSet);
        EXPECT_TRUE(oldImage.expired());
        EXPECT_TRUE(std::ranges::contains(probe.FreedSets, original));
        VkDescriptorSet samplerSet = probe.Sets.back();
        probe.WaitIdle();
        probe.FrameLimit = replacementPending.Submission.Completion.GetValue();

        scene.ReplaceDuringDescribe = true;
        const auto changedShader = submit(shared.World.GetWorld());
        ASSERT_EQ(changedShader.Diagnostics.size(), 1U);
        EXPECT_EQ(changedShader.Diagnostics.front().Status, EStatus::DEPENDENCY_CHANGED);
        EXPECT_EQ(probe.Sets.back(), samplerSet);
        probe.WaitIdle();
        probe.FrameLimit = replacement.Submission.Completion.GetValue();

        const std::size_t drawsBefore = probe.Sets.size();
        const auto variants = submit(shared.World.GetWorld(), true);
        ASSERT_TRUE(variants.Diagnostics.empty());
        ASSERT_EQ(probe.Sets.size(), drawsBefore + 2);
        EXPECT_NE(probe.Sets.back(), samplerSet);
        EXPECT_NE(probe.Sets.back(), probe.Sets[drawsBefore]);
        EXPECT_FALSE(scene.OldShader.expired());
        EXPECT_EQ(probe.VertexBuffers.back(), mesh);
        probe.FrameLimit = std::numeric_limits<std::uint64_t>::max();
        probe.WaitIdle();
        EXPECT_TRUE(submit(scene.Other).Diagnostics.empty());
        EXPECT_TRUE(scene.OldShader.expired());
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::UNSUPPORTED && validationErrors == 0) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
    EXPECT_EQ(validationErrors, 0U);
}

TEST(GraphPresentation, AutomaticPreparationPreservesIntentAcrossWsiRetryAndHandlesDeviceLoss) {
    std::size_t validationErrors = 0;
    try {
        NWindow::WindowRuntime runtime;
        NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
        auto presentation = std::make_unique<NRenderer::GraphPresentation>(
                window,
                NGraphics::PresentationConfig{.MaxActiveFrames = 3,
                                              .RequireValidation = true,
                                              .ValidationErrorHandler = [&](std::string_view message) {
                                                  ++validationErrors;
                                                  std::cerr << message << '\n';
                                              }});
        SubmissionProbe probe;
        NVulkan::NTest::SwapchainResultOverride wsi;
        AutomaticScene scene;
        SceneFrames frames;
        const auto& world = frames.Capture(scene.Shared.World.GetWorld(), scene.Shared.Resources);
        std::size_t buildCalls = 0;
        const auto attempt = [&](const NRenderer::RenderWorld& snapshot) {
            return presentation->Render(snapshot, scene.Shared.Resources, scene.GetProvider(), [&](const auto& target) {
                ++buildCalls;
                return BuildColor(snapshot, target, false);
            });
        };
        presentation->SetPresentationSize(0, 0);
        EXPECT_EQ(attempt(world).Submission.Status, ESubmissionStatus::SUSPENDED);
        EXPECT_EQ(scene.ProviderCalls, 0U);
        const auto size = window.GetFramebufferSize();
        presentation->SetPresentationSize(size.Width, size.Height);
        NVulkan::NTest::SwapchainResultOverride::NextAcquire = VK_NOT_READY;
        EXPECT_EQ(attempt(world).Submission.Status, ESubmissionStatus::NOT_READY);
        NVulkan::NTest::SwapchainResultOverride::NextAcquire = VK_ERROR_OUT_OF_DATE_KHR;
        EXPECT_EQ(attempt(world).Submission.Status, ESubmissionStatus::OUT_OF_DATE);
        EXPECT_EQ(scene.ProviderCalls, 0U);
        EXPECT_EQ(buildCalls, 0U);
        const auto accepted = Submit(*presentation, world, scene);
        EXPECT_TRUE(accepted.Submission.Completion.IsValid());
        frames.Release();
        probe.WaitIdle();

        const auto& next = frames.Capture(scene.Other, scene.Shared.Resources);
        probe.LoseDevice = true;
        const auto failed = attempt(next);
        EXPECT_EQ(failed.Submission.Status, ESubmissionStatus::FAILED);
        EXPECT_FALSE(failed.Submission.Completion.IsValid());
        EXPECT_TRUE(failed.Submission.Failure);
        EXPECT_TRUE(attempt(next).Submission.Failure);
        EXPECT_EQ(buildCalls, 1U);
        frames.Release();
        // The real driver was idle before simulating device loss. Destroy the presentation with
        // the successful frame still tracked by the presentation path, plus the failed candidate.
        presentation.reset();
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::UNSUPPORTED && validationErrors == 0) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
    EXPECT_EQ(validationErrors, 0U);
}

TEST(GraphPresentation, StandardOpaqueDrawsUseDepthAndRespectFrameRetries) {
    std::size_t validationErrors = 0;
    try {
        NWindow::WindowRuntime runtime;
        NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
        NRenderer::GraphPresentation presentation{window,
                                                  {.MaxActiveFrames = 3,
                                                   .RequireValidation = true,
                                                   .ValidationErrorHandler = [&](std::string_view message) {
                                                       ++validationErrors;
                                                       std::cerr << message << '\n';
                                                   }}};
        SubmissionProbe probe;
        NVulkan::NTest::SwapchainResultOverride wsi;
        NTextured::Scene scene;
        SceneFrames frames;
        NResources::ResourceManager& resources = scene.Resources;
        const NResources::ResourceHandle<NResources::MeshData> farMesh =
                resources.Request<NResources::MeshData>({"mesh", "far"});
        resources.PublishReady(resources.BeginLoading(farMesh),
                               std::make_shared<NResources::MeshData>(*resources.GetCpuResource(scene.Mesh)));
        scene.World.CreateEntity()
                .AddComponent<NRenderer::TransformComponent>(
                        NRenderer::TransformComponent{.Value = {.Translation = {0.0F, 0.0F, 0.5F}}})
                .AddComponent<NRenderer::RenderableComponent>(NRenderer::RenderableComponent{farMesh, scene.Material});

        scene.World.CreateEntity()
                .AddComponent<NRenderer::TransformComponent>()
                .AddComponent<NRenderer::CameraComponent>(
                        NRenderer::CameraComponent{.Projection = {-1.0F, 1.0F, 0.1F, 100.0F}});
        scene.World.CommitPending();

        std::size_t buildCalls = 0;
        bool hasDepth = false;
        const NRenderer::StandardGraphOptions options{
                .Extend =
                        [&](NRenderer::RenderGraphBuilder&, const NRenderer::StandardGraphOutputs& outputs) {
                            hasDepth = outputs.Depth.has_value();
                            EXPECT_FALSE(NCommon::TaskSystem::IsCurrentThreadWorker());
                            ++buildCalls;
                        },
        };
        const auto attempt = [&](const NRenderer::RenderWorld& world,
                                 const NRenderer::RenderPlan& plan,
                                 std::optional<std::size_t> cameraIndex) {
            const NRenderer::ViewSelection view{world.GetFrame(),
                                                800,
                                                600,
                                                cameraIndex ? std::optional{world.GetViews()[*cameraIndex]}
                                                            : std::nullopt};
            return presentation.Render(world, plan, view, resources, options);
        };
        const auto finish = [&](const NRenderer::RenderWorld& world,
                                const NRenderer::RenderPlan& plan,
                                std::optional<std::size_t> cameraIndex) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            for (;;) {
                NRenderer::GraphRenderResult result = attempt(world, plan, cameraIndex);
                if (result.Submission.Failure) {
                    std::rethrow_exception(result.Submission.Failure);
                }
                if (result.Submission.Completion.IsValid()) {
                    frames.Release();
                    return result;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    throw std::runtime_error("Timed out waiting for standard graph submission");
                }
                std::this_thread::yield();
            }
        };
        const auto submit = [&](std::optional<std::size_t> cameraIndex = 0U) {
            const NRenderer::RenderWorld& world = frames.Capture(scene.World.GetWorld(), resources);
            std::pmr::monotonic_buffer_resource arena;
            const NRenderer::RenderPlan& plan = NRenderer::Renderer::PrepareStandard(world, arena);
            return finish(world, plan, cameraIndex);
        };

        const NRenderer::RenderWorld& first = frames.Capture(scene.World.GetWorld(), resources);
        std::pmr::monotonic_buffer_resource arena;
        const NRenderer::RenderPlan& plan = NRenderer::Renderer::PrepareStandard(first, arena);
        NRenderer::RenderFrameIdentity stale = first.GetFrame();
        ++stale.Generation;
        EXPECT_THROW((void)presentation
                             .Render(first, plan, NRenderer::ViewSelection{stale, 800, 600, {}}, resources, options),
                     NCommon::Exception);
        const auto size = window.GetFramebufferSize();
        presentation.SetPresentationSize(0, 0);
        EXPECT_EQ(attempt(first, plan, std::nullopt).Submission.Status, ESubmissionStatus::SUSPENDED);
        presentation.SetPresentationSize(size.Width, size.Height);
        NVulkan::NTest::SwapchainResultOverride::NextAcquire = VK_NOT_READY;
        EXPECT_EQ(attempt(first, plan, std::nullopt).Submission.Status, ESubmissionStatus::NOT_READY);
        NVulkan::NTest::SwapchainResultOverride::NextAcquire = VK_ERROR_OUT_OF_DATE_KHR;
        EXPECT_EQ(attempt(first, plan, std::nullopt).Submission.Status, ESubmissionStatus::OUT_OF_DATE);
        EXPECT_EQ(buildCalls, 0U);
        EXPECT_EQ(probe.FrameSubmissions, 0U);
        const NRenderer::GraphRenderResult clear = finish(first, plan, std::nullopt);
        ASSERT_EQ(clear.Diagnostics.size(), 1U);
        EXPECT_EQ(clear.Diagnostics[0].Status, EStatus::CAMERA_UNAVAILABLE);
        EXPECT_TRUE(probe.IndexCounts.empty());

        const NRenderer::GraphRenderResult unknown = submit();
        ASSERT_EQ(unknown.Diagnostics.size(), 2U);
        EXPECT_EQ(unknown.Diagnostics[0].Status, EStatus::PIPELINE_UNAVAILABLE);
        EXPECT_TRUE(probe.IndexCounts.empty());
        const std::shared_ptr<const NGraphics::Material> textured = resources.GetCpuResource(scene.Material);
        Unload(resources, scene.Material);
        resources.PublishReady(
                resources.BeginLoading(scene.Material),
                std::make_shared<NGraphics::Material>(NResources::ResourceIdentity{"pipeline", "standard/opaque"}));
        const NRenderer::GraphRenderResult delayed = submit();
        ASSERT_EQ(delayed.Diagnostics.size(), 2U);
        EXPECT_EQ(delayed.Diagnostics[0].Status, EStatus::DEPENDENCY_UNAVAILABLE);
        EXPECT_TRUE(probe.IndexCounts.empty());

        NRenderer::LoadStandardGraphShaders(resources);
        Unload(resources, scene.Material);
        resources.PublishReady(resources.BeginLoading(scene.Material),
                               std::make_shared<NGraphics::Material>(
                                       NResources::ResourceIdentity{"pipeline", "standard/opaque"},
                                       std::vector(textured->GetLayout().begin(), textured->GetLayout().end()),
                                       std::vector(textured->GetBindings().begin(), textured->GetBindings().end())));
        const NRenderer::GraphRenderResult incompatible = submit();
        ASSERT_EQ(incompatible.Diagnostics.size(), 2U);
        EXPECT_EQ(incompatible.Diagnostics[0].Status, EStatus::UNSUPPORTED);
        EXPECT_TRUE(probe.IndexCounts.empty());
        Unload(resources, scene.Material);
        resources.PublishReady(
                resources.BeginLoading(scene.Material),
                std::make_shared<NGraphics::Material>(NResources::ResourceIdentity{"pipeline", "standard/opaque"}));

        const NRenderer::RenderWorld& invalid = frames.Capture(scene.World.GetWorld(), resources);
        std::pmr::monotonic_buffer_resource invalidArena;
        ASSERT_EQ(invalid.GetObjects().size(), 2U);
        ASSERT_EQ(invalid.GetViews().size(), 2U);
        ASSERT_LT(invalid.GetViews()[1].Projection.VerticalFovRadians, 0.0F);
        const NRenderer::RenderPlan& invalidPlan = NRenderer::Renderer::PrepareStandard(invalid, invalidArena);
        ASSERT_EQ(invalidPlan.GetDrawCommands().size(), 4U);
        const NRenderer::RenderObjectId invalidCameraId = invalid.GetViews()[1].Id;
        const NRenderer::GraphRenderResult invalidCamera = finish(invalid, invalidPlan, 1U);
        ASSERT_EQ(invalidCamera.Diagnostics.size(), 1U);
        EXPECT_EQ(invalidCamera.Diagnostics[0].Object, invalidCameraId);
        EXPECT_EQ(invalidCamera.Diagnostics[0].Status, EStatus::CAMERA_UNAVAILABLE);
        EXPECT_FALSE(hasDepth);
        EXPECT_TRUE(probe.IndexCounts.empty());
        EXPECT_TRUE(probe.UploadTimelines.empty());
        EXPECT_EQ(probe.FrameSubmissions, 5U);
        EXPECT_EQ(buildCalls, 5U);

        probe.StartDepthQueries();
        const NRenderer::GraphRenderResult ready = submit();
        EXPECT_TRUE(ready.Diagnostics.empty());
        EXPECT_TRUE(hasDepth);
        const std::array<std::uint64_t, 2> samples = probe.FinishDepthQueries();
        EXPECT_GT(samples[0], 0U);
        EXPECT_EQ(samples[1], 0U);
        EXPECT_EQ(probe.IndexCounts.size(), 2U);
        EXPECT_EQ(probe.FrameSubmissions, 6U);
        EXPECT_EQ(probe.UploadTimelines.size(), 0U);
        EXPECT_EQ(buildCalls, 6U);
        EXPECT_TRUE(presentation.IsCompleted(ready.Submission.Completion));

        probe.GateNextFrame(true);
        const NRenderer::GraphRenderResult previous = submit();
        EXPECT_TRUE(probe.IsFramePending());
        EXPECT_FALSE(presentation.IsCompleted(previous.Submission.Completion));
        const NRenderer::RenderWorld& pending = frames.Capture(scene.World.GetWorld(), resources);
        std::pmr::monotonic_buffer_resource pendingArena;
        const NRenderer::RenderPlan& pendingPlan = NRenderer::Renderer::PrepareStandard(pending, pendingArena);
        presentation.SetPresentationSize(0, 0);
        EXPECT_EQ(attempt(pending, pendingPlan, 0U).Submission.Status, ESubmissionStatus::SUSPENDED);
        window.SetSize({size.Width + 64, size.Height + 32});
        const NWindow::WindowSize resized = window.GetFramebufferSize();
        presentation.SetPresentationSize(resized.Width, resized.Height);
        EXPECT_EQ(attempt(pending, pendingPlan, 0U).Submission.Status, ESubmissionStatus::NOT_READY);
        EXPECT_EQ(probe.FrameSubmissions, 7U);
        EXPECT_EQ(buildCalls, 7U);
        probe.WaitIdle();
        probe.PresentDrainedFrames();
        EXPECT_TRUE(presentation.IsCompleted(previous.Submission.Completion));
        EXPECT_TRUE(finish(pending, pendingPlan, 0U).Diagnostics.empty());
        EXPECT_EQ(probe.FrameSubmissions, 8U);
        EXPECT_EQ(buildCalls, 8U);
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::UNSUPPORTED && validationErrors == 0) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
    EXPECT_EQ(validationErrors, 0U);
}

TEST(GraphPresentation, StandardTexturedDepthUsesVersionedBindingsAndAttachmentFormats) {
    std::size_t validationErrors = 0;
    try {
        NWindow::WindowRuntime runtime;
        NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
        NRenderer::GraphPresentation presentation{window,
                                                  {.MaxActiveFrames = 3,
                                                   .RequireValidation = true,
                                                   .ValidationErrorHandler = [&](std::string_view message) {
                                                       ++validationErrors;
                                                       std::cerr << message << '\n';
                                                   }}};
        SubmissionProbe probe;
        NTextured::Scene scene;
        SceneFrames frames;
        NResources::ResourceManager& resources = scene.Resources;
        const auto oldMaterial = resources.GetCpuResource(scene.Material);
        Unload(resources, scene.Material);
        resources.PublishReady(
                resources.BeginLoading(scene.Material),
                std::make_shared<NGraphics::Material>(
                        NResources::ResourceIdentity{"pipeline", "standard/opaque_textured"},
                        std::vector(oldMaterial->GetLayout().begin(), oldMaterial->GetLayout().end()),
                        std::vector(oldMaterial->GetBindings().begin(), oldMaterial->GetBindings().end())));
        const std::uint64_t materialVersion = resources.Observe(scene.Material).Lease->GetVersion();
        NRenderer::LoadStandardGraphShaders(resources);
        const auto submit = [&](bool formatVariant = false) {
            const NRenderer::RenderWorld& world = frames.Capture(scene.World.GetWorld(), resources);
            std::pmr::monotonic_buffer_resource arena;
            const NRenderer::RenderPlan& plan = NRenderer::Renderer::PrepareStandard(world, arena);
            const NRenderer::ViewSelection view{world.GetFrame(), 800, 600, world.GetViews()[0]};
            NRenderer::StandardGraphOptions options;
            if (formatVariant) {
                options.Extend = [&](NRenderer::RenderGraphBuilder& builder,
                                     const NRenderer::StandardGraphOutputs& outputs) {
                    const NGraphics::EPixelFormat format =
                            presentation.GetColorFormat() == NGraphics::EPixelFormat::RGBA8_UNORM
                                    ? NGraphics::EPixelFormat::BGRA8_UNORM
                                    : NGraphics::EPixelFormat::RGBA8_UNORM;
                    const auto color = builder.CreateTransientImage(
                            {{32, 32, 1},
                             format,
                             NGraphics::ESampleCount::X1,
                             NGraphics::ImageUsage(NGraphics::EImageUsage::ColorAttachment)});
                    const auto depth = builder.CreateTransientImage(
                            {{32, 32, 1},
                             NGraphics::EPixelFormat::D32_FLOAT,
                             NGraphics::ESampleCount::X1,
                             NGraphics::ImageUsage(NGraphics::EImageUsage::DepthStencilAttachment)});
                    NRenderer::GraphicsPassDescription pass;
                    pass.HasSideEffects = true;
                    pass.Writes = {{color, NRenderer::EResourceUsage::COLOR_ATTACHMENT_WRITE},
                                   {depth, NRenderer::EResourceUsage::DEPTH_STENCIL_WRITE}};
                    pass.ColorAttachments = {{.Resource = color}};
                    pass.DepthAttachment = NRenderer::GraphAttachment{.Resource = depth};
                    pass.DrawCommands = {plan.GetDrawCommands()[0]};
                    builder.AddDependency(outputs.OpaquePass, builder.AddGraphicsPass(std::move(pass)));
                };
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            for (;;) {
                NRenderer::GraphRenderResult result = presentation.Render(world, plan, view, resources, options);
                if (result.Submission.Failure) {
                    std::rethrow_exception(result.Submission.Failure);
                }
                if (result.Submission.Completion.IsValid()) {
                    frames.Release();
                    EXPECT_EQ(resources.Observe(scene.Material).Lease->GetVersion(), materialVersion);
                    return result;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    throw std::runtime_error("Timed out waiting for standard textured graph");
                }
                std::this_thread::yield();
            }
        };

        probe.DelayUploads = true;
        const NRenderer::GraphRenderResult loading = submit();
        ASSERT_EQ(loading.Diagnostics.size(), 1U);
        EXPECT_EQ(loading.Diagnostics[0].Status, EStatus::UPLOAD_PENDING);
        EXPECT_TRUE(probe.Sets.empty());
        probe.WaitIdle();
        probe.DelayUploads = false;
        ASSERT_TRUE(submit().Diagnostics.empty());
        ASSERT_EQ(probe.Sets.size(), 1U);
        probe.WaitIdle();

        const auto shader = resources.Request<NResources::ShaderArtifact>({"shader", "standard/opaque_textured.frag"});
        const std::weak_ptr<const NResources::ShaderArtifact> oldShader = resources.GetCpuResource(shader);
        auto replacementShader = std::make_shared<NResources::ShaderArtifact>(*resources.GetCpuResource(shader));
        const VkDescriptorSet original = probe.Sets.back();
        probe.GateNextFrame(true);
        const NRenderer::GraphRenderResult previous = submit();
        EXPECT_TRUE(previous.Diagnostics.empty());
        EXPECT_TRUE(probe.IsFramePending());
        Unload(resources, shader);
        resources.PublishReady(resources.BeginLoading(shader), std::move(replacementShader));
        ASSERT_TRUE(submit().Diagnostics.empty());
        EXPECT_FALSE(presentation.IsCompleted(previous.Submission.Completion));
        EXPECT_NE(probe.Sets.back(), original);
        EXPECT_FALSE(std::ranges::contains(probe.FreedSets, original));
        EXPECT_FALSE(oldShader.expired());
        probe.WaitIdle();
        probe.PresentDrainedFrames();
        const VkDescriptorSet shaderSet = probe.Sets.back();

        auto replacementImage = std::make_shared<NResources::ImageData>(*resources.GetCpuResource(scene.Image));
        Unload(resources, scene.Image);
        resources.PublishReady(resources.BeginLoading(scene.Image), std::move(replacementImage));
        probe.DelayUploads = true;
        const NRenderer::GraphRenderResult pending = submit();
        ASSERT_EQ(pending.Diagnostics.size(), 1U);
        EXPECT_EQ(pending.Diagnostics[0].Status, EStatus::UPLOAD_PENDING);
        probe.WaitIdle();
        probe.DelayUploads = false;
        ASSERT_TRUE(submit().Diagnostics.empty());
        const VkDescriptorSet imageSet = probe.Sets.back();
        EXPECT_NE(imageSet, shaderSet);

        auto replacementSampler =
                std::make_shared<NGraphics::SamplerDescriptor>(*resources.GetCpuResource(scene.Sampler));
        Unload(resources, scene.Sampler);
        resources.PublishReady(resources.BeginLoading(scene.Sampler), std::move(replacementSampler));
        probe.WaitIdle();
        ASSERT_TRUE(submit(true).Diagnostics.empty());
        ASSERT_EQ(probe.Sets.size(), 6U);
        EXPECT_NE(probe.Sets[probe.Sets.size() - 2], imageSet);
        EXPECT_NE(probe.Sets[probe.Sets.size() - 2], probe.Sets.back());
        EXPECT_EQ(probe.UploadTimelines.size(), 2U);
        EXPECT_EQ(probe.FrameSubmissions, 7U);
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::UNSUPPORTED && validationErrors == 0) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
    EXPECT_EQ(validationErrors, 0U);
}

std::shared_ptr<NResources::MeshData> DoubleTriangle(const NResources::MeshData& source) {
    std::vector<std::uint32_t> indices = source.GetIndices();
    indices.insert(indices.end(), source.GetIndices().begin(), source.GetIndices().end());
    return std::make_shared<NResources::MeshData>(source.GetVertices(), std::move(indices), source.GetAttributeMasks());
}

void CheckAllDraws(const SubmissionProbe& probe,
                   std::size_t first,
                   std::size_t count,
                   std::uint32_t indices,
                   VkBuffer vertexBuffer,
                   VkDescriptorSet descriptor) {
    ASSERT_EQ(probe.IndexCounts.size(), first + count);
    ASSERT_EQ(probe.VertexBuffers.size(), first + count);
    ASSERT_EQ(probe.Sets.size(), first + count);
    for (std::size_t index = first; index < first + count; ++index) {
        EXPECT_EQ(probe.IndexCounts[index], indices);
        EXPECT_EQ(probe.VertexBuffers[index], vertexBuffer);
        EXPECT_EQ(probe.Sets[index], descriptor);
    }
}

TEST(GraphPresentation, AutomaticPreparationUsesExtractedMeshAndMaterialAfterReplacement) {
    unsigned int validationErrors = 0;
    NWindow::WindowRuntime runtime;
    NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
    std::optional<SubmissionProbe> probeOwner;
    NRenderer::GraphPresentation presentation{
            window,
            {.MaxActiveFrames = 3, .RequireValidation = true, .ValidationErrorHandler = [&](std::string_view message) {
                 ++validationErrors;
                 std::cerr << message << '\n';
             }}};
    SubmissionProbe& probe = probeOwner.emplace();
    AutomaticScene scene;
    SceneFrames frames;
    auto& shared = scene.Shared;
    auto& resources = shared.Resources;
    // Make texture readiness independent of the mesh/material versions under test.
    presentation.PrepareImage(resources, shared.Image);
    const auto nextImage = resources.Request<NResources::ImageData>({"image", "review-material-replacement"});
    resources.PublishReady(resources.BeginLoading(nextImage),
                           std::make_shared<NResources::ImageData>(1,
                                                                   1,
                                                                   NResources::EImagePixelFormat::RGBA8,
                                                                   std::vector<std::uint8_t>{0, 0, 255, 255}));
    presentation.PrepareImage(resources, nextImage);
    ASSERT_EQ(probe.ImageViews.size(), 2U);
    const auto& oldFrame = frames.Capture(shared.World.GetWorld(), resources);
    ASSERT_EQ(oldFrame.GetObjects().size(), 1U);
    const std::uint64_t meshVersion = oldFrame.GetObjects()[0].Mesh.GetVersion();
    const std::uint64_t materialVersion = oldFrame.GetObjects()[0].Material.GetVersion();
    std::weak_ptr<const NResources::MeshData> oldMesh = resources.GetCpuResource(shared.Mesh);
    std::weak_ptr<const NGraphics::Material> oldMaterial = resources.GetCpuResource(shared.Material);
    auto replacementMesh = DoubleTriangle(*oldFrame.GetObjects()[0].Mesh);
    const NGraphics::Material& capturedMaterial = *oldFrame.GetObjects()[0].Material;
    std::vector<NGraphics::MaterialBinding> replacementBindings(capturedMaterial.GetBindings().begin(),
                                                                capturedMaterial.GetBindings().end());
    replacementBindings.at(0).CombinedImageSampler.Image = resources.GetIdentity(nextImage);
    auto replacementMaterial = std::make_shared<NGraphics::Material>(
            capturedMaterial.GetPipeline(),
            std::vector<NGraphics::MaterialBindingLayoutEntry>(capturedMaterial.GetLayout().begin(),
                                                               capturedMaterial.GetLayout().end()),
            std::move(replacementBindings));
    Unload(resources, shared.Mesh);
    Unload(resources, shared.Material);
    resources.PublishReady(resources.BeginLoading(shared.Mesh), std::move(replacementMesh));
    resources.PublishReady(resources.BeginLoading(shared.Material), std::move(replacementMaterial));

    probe.GateNextFrame();
    const auto oldSubmit = Submit(presentation, oldFrame, scene);
    ASSERT_TRUE(oldSubmit.Diagnostics.empty());
    ASSERT_EQ(probe.IndexCounts, (std::vector<std::uint32_t>{3}));
    VkBuffer oldBuffer = probe.VertexBuffers.at(0);
    VkDescriptorSet oldSet = probe.Sets.at(0);
    ASSERT_EQ(probe.DescriptorImages.size(), 1U);
    EXPECT_EQ(probe.DescriptorImages[0], std::make_pair(oldSet, probe.ImageViews[0]));
    frames.Release();

    // The old draw is still queued behind a real timeline wait while the
    // new snapshot evicts its allocations from the preparation cache.
    EXPECT_TRUE(probe.IsFramePending());
    const auto& newFrame = frames.Capture(shared.World.GetWorld(), resources);
    ASSERT_EQ(newFrame.GetObjects().size(), 1U);
    EXPECT_GT(newFrame.GetObjects()[0].Mesh.GetVersion(), meshVersion);
    EXPECT_GT(newFrame.GetObjects()[0].Material.GetVersion(), materialVersion);
    const auto newSubmit = Submit(presentation, newFrame, scene);
    ASSERT_TRUE(newSubmit.Diagnostics.empty());
    ASSERT_EQ(probe.IndexCounts, (std::vector<std::uint32_t>{3, 6}));
    EXPECT_NE(probe.VertexBuffers.back(), oldBuffer);
    EXPECT_NE(probe.Sets.back(), oldSet);
    VkBuffer newBuffer = probe.VertexBuffers.back();
    VkDescriptorSet newSet = probe.Sets.back();
    ASSERT_EQ(probe.DescriptorImages.size(), 2U);
    EXPECT_EQ(probe.DescriptorImages[1], std::make_pair(newSet, probe.ImageViews[1]));
    frames.Release();
    EXPECT_TRUE(probe.IsFramePending());
    EXPECT_FALSE(presentation.IsCompleted(oldSubmit.Submission.Completion));
    EXPECT_FALSE(oldMesh.expired());
    EXPECT_FALSE(oldMaterial.expired());
    EXPECT_FALSE(std::ranges::contains(probe.FreedSets, oldSet));

    probe.WaitIdle();
    probe.PresentDrainedFrames();
    EXPECT_FALSE(probe.FreedBeforeDrain);
    probe.FrameLimit = oldSubmit.Submission.Completion.GetValue();
    EXPECT_TRUE(presentation.IsCompleted(oldSubmit.Submission.Completion));
    EXPECT_FALSE(presentation.IsCompleted(newSubmit.Submission.Completion));
    EXPECT_TRUE(Submit(presentation, frames.Capture(shared.World.GetWorld(), resources), scene).Diagnostics.empty());
    frames.Release();
    EXPECT_TRUE(oldMesh.expired());
    EXPECT_TRUE(oldMaterial.expired());
    EXPECT_TRUE(std::ranges::contains(probe.FreedSets, oldSet));
    CheckAllDraws(probe, 2, 1, 6, newBuffer, newSet);
    EXPECT_EQ(validationErrors, 0U);
}

TEST(GraphPresentation, AutomaticPreparationRecordsMixedDrawsInSecondariesAcrossGenerations) {
    std::atomic_uint validationErrors{0};
    NWindow::WindowRuntime runtime;
    NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
    NCommon::TaskSystem workers{3};
    NRenderer::GraphPresentation presentation{window,
                                              {.MaxActiveFrames = 3,
                                               .RequireValidation = true,
                                               .ValidationErrorHandler =
                                                       [&](std::string_view message) {
                                                           ++validationErrors;
                                                           std::cerr << message << '\n';
                                                       }},
                                              {NRenderer::EGraphRecordingMode::PARALLEL, &workers}};
    SubmissionProbe probe;
    probe.RequireConcurrentSecondaries = true;
    AutomaticScene scene;
    auto& shared = scene.Shared;
    auto& resources = shared.Resources;
    presentation.PrepareImage(resources, shared.Image);
    const auto unavailable = resources.Request<NGraphics::Material>({"material", "review-skip"});
    resources.PublishReady(
            resources.BeginLoading(unavailable),
            std::make_shared<NGraphics::Material>(NResources::ResourceIdentity{"pipeline", "unavailable"}));
    constexpr std::size_t ready = 70;
    constexpr std::size_t skipped = 10;
    const auto fill = [&](NEcs::World& world) {
        for (std::size_t index = 0; index < ready + skipped; ++index) {
            if (index % 8 != 0) {
                AddObject(world, shared);
                continue;
            }
            const NEcs::Entity entity = world.CreateEntity();
            world.AddComponent<NRenderer::TransformComponent>(entity);
            world.AddComponent<NRenderer::RenderableComponent>(
                    entity,
                    NRenderer::RenderableComponent{shared.Mesh, unavailable});
        }
    };
    NEcs::World original;
    fill(original);
    SceneFrames frames;
    const auto& firstFrame = frames.Capture(original, resources);
    ASSERT_EQ(firstFrame.GetObjects().size(), ready + skipped);
    const auto first = Submit(presentation, firstFrame, scene);
    frames.Release();
    ASSERT_EQ(first.Diagnostics.size(), skipped);
    EXPECT_GT(probe.SecondaryBegins.load(), 1U);
    EXPECT_TRUE(probe.OverlappedSecondaries);
    EXPECT_EQ(probe.ExecutedSecondaries, probe.SecondaryBegins.load());
    CheckAllDraws(probe, 0, ready, 3, probe.VertexBuffers.at(0), probe.Sets.at(0));
    VkBuffer firstBuffer = probe.VertexBuffers.at(0);
    VkDescriptorSet firstSet = probe.Sets.at(0);

    auto newMesh = DoubleTriangle(*resources.GetCpuResource(shared.Mesh));
    auto newMaterial = std::make_shared<NGraphics::Material>(*resources.GetCpuResource(shared.Material));
    const auto oldMesh = shared.Mesh;
    const auto oldMaterial = shared.Material;
    const auto meshIdentity = resources.GetIdentity(oldMesh);
    const auto materialIdentity = resources.GetIdentity(oldMaterial);
    Unload(resources, oldMesh);
    resources.Forget(oldMesh);
    Unload(resources, oldMaterial);
    resources.Forget(oldMaterial);
    shared.Mesh = resources.Request<NResources::MeshData>(meshIdentity);
    shared.Material = resources.Request<NGraphics::Material>(materialIdentity);
    ASSERT_NE(shared.Mesh.GetGeneration(), oldMesh.GetGeneration());
    ASSERT_NE(shared.Material.GetGeneration(), oldMaterial.GetGeneration());
    resources.PublishReady(resources.BeginLoading(shared.Mesh), std::move(newMesh));
    resources.PublishReady(resources.BeginLoading(shared.Material), std::move(newMaterial));

    NEcs::World replacement;
    const NEcs::Entity recycled = replacement.CreateEntity();
    replacement.DestroyEntity(recycled);
    fill(replacement);
    for (std::size_t frame = 1; frame < 4; ++frame) {
        const auto& snapshot = frames.Capture(replacement, resources);
        const auto generation = snapshot.GetFrame().Generation;
        if (frame == 3) {
            EXPECT_GT(generation, 1U);
        }
        const std::size_t lastSecondaries = probe.ExecutedSecondaries;
        const auto result = Submit(presentation, snapshot, scene);
        frames.Release();
        ASSERT_EQ(result.Diagnostics.size(), skipped);
        EXPECT_TRUE(std::ranges::all_of(result.Diagnostics, [](const auto& diagnostic) {
            return diagnostic.Status == EStatus::PIPELINE_UNAVAILABLE &&
                   diagnostic.Policy == NRenderer::EResourceReadinessPolicy::SKIP_OBJECT;
        }));
        EXPECT_GT(probe.ExecutedSecondaries, lastSecondaries + 1);
        EXPECT_EQ(probe.ExecutedSecondaries, probe.SecondaryBegins.load());
        ASSERT_GT(probe.Sets.size(), ready);
        EXPECT_NE(probe.VertexBuffers[ready], firstBuffer);
        EXPECT_NE(probe.Sets[ready], firstSet);
        CheckAllDraws(probe, frame * ready, ready, 6, probe.VertexBuffers[ready], probe.Sets[ready]);
    }
    EXPECT_EQ(validationErrors.load(), 0U);
}

TEST(GraphPresentation, AutomaticAndExplicitPreparationShareStagingAndDrainAnUnfinishedSubmit) {
    unsigned int validationErrors = 0;
    NWindow::WindowRuntime runtime;
    NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
    std::optional<SubmissionProbe> probeOwner;
    auto presentation = std::make_unique<NRenderer::GraphPresentation>(
            window,
            NGraphics::PresentationConfig{.MaxActiveFrames = 3,
                                          .RequireValidation = true,
                                          .ValidationErrorHandler = [&](std::string_view message) {
                                              ++validationErrors;
                                              std::cerr << message << '\n';
                                          }});
    SubmissionProbe& probe = probeOwner.emplace();
    AutomaticScene scene;
    SceneFrames frames;
    auto& shared = scene.Shared;
    auto& resources = shared.Resources;
    const auto explicitImage = resources.Request<NResources::ImageData>({"image", "review-explicit"});
    const auto publishLarge = [&](NResources::ResourceHandle<NResources::ImageData> handle) {
        // Each upload is 36 MiB, so both cannot stay in flight against the
        // existing 64 MiB staging budget of the presentation.
        constexpr std::uint32_t width = 4096;
        constexpr std::uint32_t height = 2304;
        resources.PublishReady(resources.BeginLoading(handle),
                               std::make_shared<NResources::ImageData>(
                                       width,
                                       height,
                                       NResources::EImagePixelFormat::RGBA8,
                                       std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 4, 32)));
    };
    Unload(resources, shared.Image);
    publishLarge(shared.Image);
    publishLarge(explicitImage);
    probe.DelayUploads = true;
    const auto pending = Submit(*presentation, frames.Capture(shared.World.GetWorld(), resources), scene);
    ASSERT_EQ(pending.Diagnostics.size(), 1U);
    EXPECT_EQ(pending.Diagnostics.front().Status, EStatus::UPLOAD_PENDING);
    frames.Release();
    ASSERT_EQ(probe.UploadTimelines.size(), 1U);
    try {
        presentation->PrepareImage(resources, explicitImage);
        ADD_FAILURE() << "Separate upload budgets would let the explicit upload through";
    } catch (const NCommon::Exception& error) {
        EXPECT_EQ(error.code(), NCommon::EError::NOT_READY);
    }
    EXPECT_EQ(probe.UploadTimelines.size(), 1U);
    probe.DelayUploads = false;
    presentation->PrepareImage(resources, shared.Image);
    presentation->PrepareImage(resources, explicitImage);
    ASSERT_EQ(probe.UploadTimelines.size(), 2U);
    EXPECT_EQ(probe.UploadTimelines.front(), probe.UploadTimelines.back());

    presentation->PrepareMesh(std::move(*resources.TryAcquire(shared.Mesh)));
    presentation->PrepareSampler(resources, shared.Sampler);
    presentation->PrepareMaterial(std::move(*resources.TryAcquire(shared.Material)),
                                  scene.GetExplicitPipeline(presentation->GetColorFormat()));
    const auto& explicitFrame = frames.Capture(shared.World.GetWorld(), resources);
    const auto explicitSubmit = presentation->Render(explicitFrame.GetFrame(), [&](const auto& target) {
        return BuildColor(explicitFrame, target, false);
    });
    ASSERT_TRUE(explicitSubmit.Completion.IsValid());
    ASSERT_EQ(probe.Sets.size(), 1U);
    frames.Release();

    std::weak_ptr<const NResources::MeshData> meshUse = resources.GetCpuResource(shared.Mesh);
    std::weak_ptr<const NGraphics::Material> materialUse = resources.GetCpuResource(shared.Material);
    std::weak_ptr<const NResources::ImageData> imageUse = resources.GetCpuResource(shared.Image);
    probe.GateNextFrame();
    const auto last = Submit(*presentation, frames.Capture(shared.World.GetWorld(), resources), scene);
    ASSERT_TRUE(last.Diagnostics.empty());
    ASSERT_EQ(probe.Sets.size(), 2U);
    EXPECT_NE(probe.Sets[0], probe.Sets[1]);
    VkDescriptorSet automaticSet = probe.Sets.back();
    frames.Release();
    Unload(resources, shared.Mesh);
    Unload(resources, shared.Material);
    Unload(resources, shared.Image);
    EXPECT_TRUE(probe.IsFramePending());
    EXPECT_FALSE(presentation->IsCompleted(last.Submission.Completion));
    EXPECT_EQ(probe.DeviceIdleCalls, 0U);
    EXPECT_FALSE(meshUse.expired());
    EXPECT_FALSE(materialUse.expired());
    EXPECT_FALSE(imageUse.expired());

    presentation.reset();
    EXPECT_EQ(probe.DrainedPendingFrames, 1U);
    EXPECT_FALSE(probe.FreedBeforeDrain);
    EXPECT_TRUE(std::ranges::contains(probe.FreedSets, automaticSet));
    EXPECT_TRUE(meshUse.expired());
    EXPECT_TRUE(materialUse.expired());
    EXPECT_TRUE(imageUse.expired());
    EXPECT_EQ(validationErrors, 0U);
}

// Keep SceneRuntime's immutable publication and PresentationRuntime's registered completion,
// while using this file's deterministic test-only pipeline provider for real GraphPresentation submits.
class ProbeGameOutput final: public NApplication::NRuntime::IGameOutput {
public:
    ProbeGameOutput(NWindow::Window& window, const NGraphics::PresentationConfig& config, AutomaticScene& scene)
        : m_presentation(window, config)
        , m_scene(scene) {
    }

    void Start() override {
    }

    void SetPresentationSize(int width, int height) override {
        m_presentation.SetPresentationSize(width, height);
    }

    NGraphics::FrameSubmissionSetResult TrySubmit(const NRenderer::RenderWorld& world,
                                                  const NRenderer::RenderPlan& plan) override {
        m_submittedWorlds.push_back(&world);
        EXPECT_EQ(world.GetFrame(), plan.GetFrame());
        const NRenderer::GraphRenderResult result =
                m_presentation.Render(world, m_scene.Shared.Resources, m_scene.GetProvider(), [&](const auto& target) {
                    return BuildColor(world, target, false);
                });
        return {.Status = result.Submission.Status,
                .Completion = NGraphics::CompletionSet{result.Submission.Completion},
                .Failure = result.Submission.Failure};
    }

    [[nodiscard]] NGraphics::ECompletionStatus
    GetCompletionStatus(const NGraphics::CompletionSet& completion) const override {
        return NRenderer::NInternal::GraphCompletionAccess::GetStatus(m_presentation, completion);
    }

    [[nodiscard]] NGraphics::ESubmissionDrainStatus
    DrainSubmissions(const NGraphics::CompletionSet& completion) override {
        return NRenderer::NInternal::GraphCompletionAccess::Drain(m_presentation, completion);
    }

    void Stop() noexcept override {
    }

    [[nodiscard]] const std::vector<const NRenderer::RenderWorld*>& GetSubmittedWorlds() const noexcept {
        return m_submittedWorlds;
    }

private:
    NRenderer::GraphPresentation m_presentation;
    AutomaticScene& m_scene;
    std::vector<const NRenderer::RenderWorld*> m_submittedWorlds;
};

class ScopeExit final {
public:
    explicit ScopeExit(std::function<void()> callback)
        : m_callback(std::move(callback)) {
    }

    ~ScopeExit() {
        if (m_callback) {
            m_callback();
        }
    }

    void Dismiss() noexcept {
        m_callback = {};
    }

private:
    std::function<void()> m_callback;
};

void CleanupDeferredProbe(SubmissionProbe& probe,
                          NApplication::NRuntime::PresentationRuntime& presentation,
                          NEngine::Engine* engine) {
    if (probe.HasGate()) {
        const bool released = probe.ReleaseGateAndWait(std::chrono::seconds{5});
        EXPECT_TRUE(released);
        if (!released) {
            if (probe.IsDeviceLost()) {
                probe.AbandonAfterDeviceLoss();
            } else {
                ADD_FAILURE() << "SubmissionProbe gate release was not confirmed; refusing blocking shutdown";
                std::abort();
            }
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (presentation.GetDiagnostics().Completed < presentation.GetDiagnostics().Submitted &&
           std::chrono::steady_clock::now() < deadline) {
        try {
            presentation.Pump(160, 120);
        } catch (...) {
            break;
        }
        std::this_thread::yield();
    }
    if (engine != nullptr) {
        engine->Stop();
    }
    if (probe.Device != VK_NULL_HANDLE && !probe.IsDeviceLost()) {
        probe.ConfirmIdle(vkDeviceWaitIdle(probe.Device));
    }
    if (probe.IsDeviceLost()) {
        probe.AbandonAfterDeviceLoss();
    } else if (!probe.HasGate()) {
        probe.PresentDrainedFrames();
        if (probe.Device != VK_NULL_HANDLE) {
            probe.ConfirmIdle(vkDeviceWaitIdle(probe.Device));
        }
    }
    probe.Detach();
}

template<typename Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

TEST(GraphPresentation, SceneUnloadRetainsSnapshotUntilNativeCompletion) {
    std::atomic_uint validationErrors{0};
    try {
        NWindow::WindowRuntime runtime;
        NWindow::WindowConfig windowConfig{NWindow::EWindowType::GLFW};
        windowConfig.Title = "Scene unload native GPU lifetime";
        windowConfig.Size = {.Width = 160, .Height = 120};
        NWindow::Window window{windowConfig};
        AutomaticScene scene;
        NGraphics::PresentationConfig config{.MaxActiveFrames = 2,
                                             .RequireValidation = true,
                                             .ValidationErrorHandler = [&](std::string_view message) {
                                                 ++validationErrors;
                                                 std::cerr << message << '\n';
                                             }};
        SubmissionProbe probe{SubmissionProbe::Attachment::AfterDeviceCreation};
        NVulkan::NInternal::VulkanBufferDestructionObserver bufferObserver;
        std::unique_ptr<ProbeGameOutput> output;
        {
            NVulkan::NInternal::ScopedVulkanDeviceFunctionResolver resolverScope{bufferObserver, vkGetDeviceProcAddr};
            output = std::make_unique<ProbeGameOutput>(window, config, scene);
        }
        ProbeGameOutput* outputProbe = output.get();
        NApplication::NRuntime::PresentationRuntime presentation{std::move(output)};
        std::unique_ptr<NEngine::Engine> engine;
        ScopeExit cleanup{[&] { CleanupDeferredProbe(probe, presentation, engine.get()); }};
        ASSERT_TRUE(probe.AttachAfterDeviceCreation(bufferObserver));
        presentation.Start();

        NScene::SceneManager scenes;
        const auto createMesh = [&](const char* key) {
            const auto handle = scene.Shared.Resources.Request<NResources::MeshData>({"mesh", key});
            const auto source = scene.Shared.Resources.GetCpuResource(scene.Shared.Mesh);
            std::vector<NResources::MeshVertex> vertices(source->GetVertices().begin(), source->GetVertices().end());
            std::vector<std::uint32_t> indices(source->GetIndices().begin(), source->GetIndices().end());
            std::vector<std::uint8_t> masks(source->GetAttributeMasks().begin(), source->GetAttributeMasks().end());
            scene.Shared.Resources.PublishReady(
                    scene.Shared.Resources.BeginLoading(handle),
                    std::make_shared<NResources::MeshData>(std::move(vertices), std::move(indices), std::move(masks)));
            return handle;
        };
        const auto createMaterial = [&](const char* key) {
            const auto handle = scene.Shared.Resources.Request<NGraphics::Material>({"material", key});
            scene.Shared.Resources.PublishReady(scene.Shared.Resources.BeginLoading(handle),
                                                std::make_shared<NGraphics::Material>(
                                                        *scene.Shared.Resources.GetCpuResource(scene.Shared.Material)));
            return handle;
        };

        const auto meshA = createMesh("scene-a-native-lifetime");
        const auto materialA = createMaterial("scene-a-native-lifetime");
        const auto meshB = createMesh("scene-b-native-lifetime");
        const auto materialB = createMaterial("scene-b-native-lifetime");
        const std::weak_ptr<const NResources::MeshData> oldMesh = scene.Shared.Resources.GetCpuResource(meshA);
        const std::weak_ptr<const NGraphics::Material> oldMaterial = scene.Shared.Resources.GetCpuResource(materialA);

        const NScene::SceneHandle sceneA = scenes.CreateScene("native-lifetime-A");
        std::shared_ptr<NScene::Scene> sourceA = scenes.Acquire(sceneA);
        const std::uint64_t worldAId = sourceA->GetWorld().GetEntityReference({}).WorldId;
        const NEcs::Entity objectA = sourceA->GetWorld().CreateEntity();
        sourceA->GetWorld().AddComponent<NRenderer::TransformComponent>(objectA);
        sourceA->GetWorld().AddComponent<NRenderer::RenderableComponent>(
                objectA,
                NRenderer::RenderableComponent{meshA, materialA});
        const std::weak_ptr<const NScene::Scene> sceneALifetime = sourceA;

        const NScene::SceneHandle sceneB = scenes.CreateScene("native-lifetime-B");
        const std::shared_ptr<NScene::Scene> sourceB = scenes.Acquire(sceneB);
        const std::uint64_t worldBId = sourceB->GetWorld().GetEntityReference({}).WorldId;
        EXPECT_NE(worldBId, worldAId);
        const NEcs::Entity objectB = sourceB->GetWorld().CreateEntity();
        sourceB->GetWorld().AddComponent<NRenderer::TransformComponent>(objectB);
        sourceB->GetWorld().AddComponent<NRenderer::RenderableComponent>(
                objectB,
                NRenderer::RenderableComponent{meshB, materialB});

        auto frameRuntime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
                scene.Shared.Resources,
                [&](const auto& frame, const auto&, const auto& snapshot, const auto& plan) {
                    presentation.Consume(frame, snapshot, plan);
                },
                [&] { presentation.Drain(); });
        NApplication::NRuntime::SceneRuntime* host = frameRuntime.get();
        engine = NEngine::NRuntime::EngineFactory::Create({.MaxActiveFrames = 2, .WorkerCount = 2},
                                                          std::move(frameRuntime));
        engine->Start();

        const auto pumpUntilSubmitted = [&](std::uint64_t expected) {
            return WaitUntil(
                           [&] {
                               presentation.Pump(160, 120);
                               return presentation.GetDiagnostics().Submitted >= expected ||
                                      engine->GetLastError().has_value();
                           },
                           std::chrono::seconds{5}) &&
                   presentation.GetDiagnostics().Submitted >= expected && !engine->GetLastError();
        };
        const auto submitFrame = [&](std::function<void(NScene::SceneManager&)> publish, std::uint64_t expected) {
            const auto frame = host->TryBeginFrame(*engine, scenes, publish);
            if (!frame || !engine->CompleteUserUpdate(*frame)) {
                return false;
            }
            const bool drawn = WaitUntil(
                    [&] {
                        const bool accepted = engine->Draw();
                        presentation.Pump(160, 120);
                        return accepted || engine->GetLastError().has_value();
                    },
                    std::chrono::seconds{5});
            return drawn && !engine->GetLastError() && pumpUntilSubmitted(expected);
        };
        const auto waitForCompletion = [&](std::uint64_t expected) {
            return WaitUntil(
                           [&] {
                               presentation.Pump(160, 120);
                               return presentation.GetDiagnostics().Completed >= expected ||
                                      engine->GetLastError().has_value();
                           },
                           std::chrono::seconds{5}) &&
                   presentation.GetDiagnostics().Completed >= expected && !engine->GetLastError();
        };

        ASSERT_TRUE(submitFrame([&](NScene::SceneManager& registry) { registry.Activate(sceneA); }, 1U));
        ASSERT_TRUE(waitForCompletion(1U));
        ASSERT_TRUE(WaitUntil(
                [&] {
                    (void)engine->CanAcceptUpdate();
                    return engine->GetGpuRecycledFrameCount() >= 1U;
                },
                std::chrono::seconds{5}));

        probe.GateNextFrame();
        ASSERT_TRUE(submitFrame({}, 2U));
        ASSERT_TRUE(probe.IsGatedCompletionPending());
        ASSERT_FALSE(probe.VertexBuffers.empty());
        ASSERT_FALSE(probe.Sets.empty());
        const VkBuffer oldBuffer = probe.VertexBuffers.back();
        const VkDescriptorSet oldSet = probe.Sets.back();
        EXPECT_EQ(probe.GetGatedVertexBuffer(), oldBuffer);
        ASSERT_TRUE(bufferObserver.IsRegistered());
        ASSERT_TRUE(bufferObserver.Observe(oldBuffer));
        EXPECT_FALSE(bufferObserver.HasFailure());
        EXPECT_EQ(bufferObserver.GetDestroyCount(oldBuffer), 0U);

        sourceA.reset();
        const auto frameB = host->TryBeginFrame(*engine, scenes, [&](NScene::SceneManager& registry) {
            registry.Activate(sceneB);
            registry.Unload(sceneA);
        });
        ASSERT_TRUE(frameB);
        EXPECT_FALSE(scenes.IsRegistered(sceneA));
        ASSERT_TRUE(WaitUntil([&] { return sceneALifetime.expired(); }, std::chrono::seconds{5}));
        ASSERT_TRUE(engine->CompleteUserUpdate(*frameB));
        const bool drawnB = WaitUntil(
                [&] {
                    const bool accepted = engine->Draw();
                    presentation.Pump(160, 120);
                    return accepted || engine->GetLastError().has_value();
                },
                std::chrono::seconds{5});
        ASSERT_TRUE(drawnB);
        ASSERT_TRUE(pumpUntilSubmitted(3U));

        Unload(scene.Shared.Resources, meshA);
        Unload(scene.Shared.Resources, materialA);
        EXPECT_FALSE(oldMesh.expired());
        EXPECT_FALSE(oldMaterial.expired());
        ASSERT_GE(outputProbe->GetSubmittedWorlds().size(), 3U);
        const NRenderer::RenderWorld* oldSnapshot = outputProbe->GetSubmittedWorlds()[1];
        ASSERT_NE(oldSnapshot, nullptr);
        EXPECT_EQ(oldSnapshot->GetFrame().ApplicationFrameIndex, 1U);
        EXPECT_EQ(oldSnapshot->GetDelta().WorldId, worldAId);
        ASSERT_EQ(oldSnapshot->GetObjects().size(), 1U);
        EXPECT_TRUE(oldSnapshot->GetObjects()[0].Mesh.IsValid());

        const NRenderer::RenderWorld* newSnapshot = outputProbe->GetSubmittedWorlds()[2];
        ASSERT_NE(newSnapshot, nullptr);
        EXPECT_EQ(newSnapshot->GetFrame().ApplicationFrameIndex, 2U);
        EXPECT_EQ(newSnapshot->GetDelta().WorldId, worldBId);
        ASSERT_EQ(newSnapshot->GetObjects().size(), 1U);
        const NRenderer::RenderObject& newObject = newSnapshot->GetObjects()[0];
        EXPECT_TRUE(newObject.Mesh.IsValid());
        EXPECT_TRUE(newObject.Material.IsValid());
        EXPECT_EQ(newObject.Mesh.GetResource(), meshB);
        EXPECT_EQ(newObject.Material.GetResource(), materialB);
        EXPECT_EQ(newObject.MeshIdentity, scene.Shared.Resources.GetIdentity(meshB));
        EXPECT_EQ(newObject.MaterialIdentity, scene.Shared.Resources.GetIdentity(materialB));
        EXPECT_TRUE(probe.IsGatedCompletionPending());
        EXPECT_FALSE(probe.FreedBeforeDrain);
        EXPECT_FALSE(probe.FreedGatedBufferBeforeCompletion);
        EXPECT_EQ(std::find(probe.FreedBuffers.begin(), probe.FreedBuffers.end(), oldBuffer), probe.FreedBuffers.end());
        EXPECT_EQ(bufferObserver.GetDestroyCount(oldBuffer), 0U);
        EXPECT_FALSE(bufferObserver.HasFailure());
        EXPECT_EQ(std::find(probe.FreedSets.begin(), probe.FreedSets.end(), oldSet), probe.FreedSets.end());
        EXPECT_NE(probe.VertexBuffers.back(), oldBuffer);
        (void)engine->CanAcceptUpdate();
        EXPECT_EQ(engine->GetGpuRecycledFrameCount(), 1U);
        EXPECT_FALSE(host->TryBeginFrame(*engine, scenes).has_value());

        ASSERT_TRUE(probe.ReleaseGateAndWait(std::chrono::seconds{5}));
        EXPECT_FALSE(probe.IsGatedCompletionPending());
        ASSERT_TRUE(waitForCompletion(3U));
        probe.PresentDrainedFrames();
        ASSERT_TRUE(WaitUntil(
                [&] {
                    (void)engine->CanAcceptUpdate();
                    return engine->GetGpuRecycledFrameCount() >= 3U;
                },
                std::chrono::seconds{5}));

        ASSERT_TRUE(submitFrame({}, 4U));
        ASSERT_TRUE(waitForCompletion(4U));
        probe.PresentDrainedFrames();
        ASSERT_TRUE(WaitUntil(
                [&] {
                    (void)engine->CanAcceptUpdate();
                    return engine->GetGpuRecycledFrameCount() >= 4U;
                },
                std::chrono::seconds{5}));
        EXPECT_FALSE(oldMesh.expired());
        EXPECT_FALSE(oldMaterial.expired());
        EXPECT_EQ(std::find(probe.FreedBuffers.begin(), probe.FreedBuffers.end(), oldBuffer), probe.FreedBuffers.end());
        EXPECT_EQ(bufferObserver.GetDestroyCount(oldBuffer), 0U);
        EXPECT_FALSE(bufferObserver.HasFailure());
        EXPECT_EQ(std::find(probe.FreedSets.begin(), probe.FreedSets.end(), oldSet), probe.FreedSets.end());

        const auto oldBufferRetired = [&] { return bufferObserver.GetDestroyCount(oldBuffer) != 0U; };
        const auto oldSetRetired = [&] {
            return std::find(probe.FreedSets.begin(), probe.FreedSets.end(), oldSet) != probe.FreedSets.end();
        };
        constexpr std::uint64_t cacheIdleFrames = 120U;
        constexpr std::uint64_t retirementFrameBudget = cacheIdleFrames + 2U;
        std::uint64_t submittedFrames = 4U;
        std::uint64_t retirementFrames = 0;
        // Prepared graph assets stay warm after logical unload and retire after the bounded idle-cache window.
        while ((!oldMesh.expired() || !oldMaterial.expired() || !oldBufferRetired() || !oldSetRetired()) &&
               retirementFrames < retirementFrameBudget) {
            ++submittedFrames;
            ASSERT_TRUE(submitFrame({}, submittedFrames));
            ASSERT_TRUE(waitForCompletion(submittedFrames));
            ASSERT_TRUE(WaitUntil(
                    [&] {
                        (void)engine->CanAcceptUpdate();
                        return engine->GetGpuRecycledFrameCount() >= submittedFrames;
                    },
                    std::chrono::seconds{5}));
            ++retirementFrames;
        }
        EXPECT_GT(retirementFrames, 0U);
        EXPECT_TRUE(oldMesh.expired());
        EXPECT_TRUE(oldMaterial.expired());
        EXPECT_TRUE(oldBufferRetired());
        EXPECT_EQ(bufferObserver.GetDestroyCount(oldBuffer), 1U);
        EXPECT_FALSE(bufferObserver.HasFailure());
        EXPECT_TRUE(oldSetRetired());
        EXPECT_FALSE(probe.FreedBeforeDrain);
        EXPECT_FALSE(probe.FreedGatedBufferBeforeCompletion);
        EXPECT_EQ(validationErrors.load(), 0U);
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::UNSUPPORTED && validationErrors.load() == 0U) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    }
}

TEST(SubmissionProbeCleanup, ExceptionAfterGatedFrameDrainsBeforeDetach) {
    std::atomic_uint validationErrors{0};
    bool cleaned = false;
    const auto leaveAfterGate = [&] {
        NWindow::WindowRuntime runtime;
        NWindow::WindowConfig windowConfig{NWindow::EWindowType::GLFW};
        windowConfig.Size = {.Width = 160, .Height = 120};
        NWindow::Window window{windowConfig};
        AutomaticScene scene;
        NGraphics::PresentationConfig config{.MaxActiveFrames = 2,
                                             .RequireValidation = true,
                                             .ValidationErrorHandler = [&](std::string_view message) {
                                                 ++validationErrors;
                                                 std::cerr << message << '\n';
                                             }};
        SubmissionProbe probe{SubmissionProbe::Attachment::AfterDeviceCreation};
        NVulkan::NInternal::VulkanBufferDestructionObserver bufferObserver;
        std::unique_ptr<ProbeGameOutput> output;
        {
            NVulkan::NInternal::ScopedVulkanDeviceFunctionResolver resolverScope{bufferObserver, vkGetDeviceProcAddr};
            output = std::make_unique<ProbeGameOutput>(window, config, scene);
        }
        NApplication::NRuntime::PresentationRuntime presentation{std::move(output)};
        std::unique_ptr<NEngine::Engine> engine;
        ScopeExit cleanup{[&] {
            CleanupDeferredProbe(probe, presentation, engine.get());
            cleaned = true;
        }};
        ASSERT_TRUE(probe.AttachAfterDeviceCreation(bufferObserver));
        presentation.Start();

        NScene::SceneManager scenes;
        const NScene::SceneHandle sceneHandle = scenes.CreateScene("probe-exception-cleanup");
        const std::shared_ptr<NScene::Scene> source = scenes.Acquire(sceneHandle);
        const NEcs::Entity object = source->GetWorld().CreateEntity();
        source->GetWorld().AddComponent<NRenderer::TransformComponent>(object);
        source->GetWorld().AddComponent<NRenderer::RenderableComponent>(
                object,
                NRenderer::RenderableComponent{scene.Shared.Mesh, scene.Shared.Material});

        auto frameRuntime = std::make_unique<NApplication::NRuntime::SceneRuntime>(
                scene.Shared.Resources,
                [&](const auto& frame, const auto&, const auto& snapshot, const auto& plan) {
                    presentation.Consume(frame, snapshot, plan);
                },
                [&] { presentation.Drain(); });
        NApplication::NRuntime::SceneRuntime* host = frameRuntime.get();
        engine = NEngine::NRuntime::EngineFactory::Create({.MaxActiveFrames = 2, .WorkerCount = 2},
                                                          std::move(frameRuntime));
        engine->Start();
        const auto submitFrame = [&](std::function<void(NScene::SceneManager&)> publish, std::uint64_t expected) {
            const auto frame = host->TryBeginFrame(*engine, scenes, publish);
            if (!frame || !engine->CompleteUserUpdate(*frame)) {
                return false;
            }
            const bool drawn = WaitUntil(
                    [&] {
                        const bool accepted = engine->Draw();
                        presentation.Pump(160, 120);
                        return accepted || engine->GetLastError().has_value();
                    },
                    std::chrono::seconds{5});
            return drawn && !engine->GetLastError() &&
                   WaitUntil(
                           [&] {
                               presentation.Pump(160, 120);
                               return presentation.GetDiagnostics().Submitted >= expected ||
                                      engine->GetLastError().has_value();
                           },
                           std::chrono::seconds{5}) &&
                   presentation.GetDiagnostics().Submitted >= expected && !engine->GetLastError();
        };

        ASSERT_TRUE(submitFrame([&](NScene::SceneManager& registry) { registry.Activate(sceneHandle); }, 1U));
        ASSERT_TRUE(WaitUntil(
                [&] {
                    presentation.Pump(160, 120);
                    (void)engine->CanAcceptUpdate();
                    return presentation.GetDiagnostics().Completed >= 1U && engine->GetGpuRecycledFrameCount() >= 1U;
                },
                std::chrono::seconds{5}));
        probe.GateNextFrame();
        ASSERT_TRUE(submitFrame({}, 2U));
        ASSERT_TRUE(probe.IsGatedCompletionPending());
        throw std::runtime_error("leave after native gate for cleanup regression");
    };
    bool caughtGateExit = false;
    try {
        leaveAfterGate();
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::UNSUPPORTED && validationErrors.load() == 0U) {
            GTEST_SKIP() << error.GetMessage();
        }
        throw;
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "leave after native gate for cleanup regression");
        caughtGateExit = true;
    }
    EXPECT_TRUE(caughtGateExit);
    EXPECT_TRUE(cleaned);
    EXPECT_EQ(validationErrors.load(), 0U);
}

} // namespace

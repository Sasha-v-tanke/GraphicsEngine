#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <vulkan.h>

#include <gtest/gtest.h>
#include <math/camera.h>
#include <samples/sample_7_model/scenario.h>

namespace {

constexpr std::uint32_t SIZE = 64;
constexpr VkDeviceSize BYTES = SIZE * SIZE * 4;
constexpr std::array<std::uint8_t, 4> CLEAR_BYTES = {17, 43, 91, 64};

void Require(VkResult result) {
    if (result != VK_SUCCESS) {
        throw std::runtime_error("Native raster readback failed: " + std::to_string(result));
    }
}

struct RasterPixels {
    std::vector<std::uint8_t> Bytes;
    std::uint64_t Samples = 0;
    std::size_t SecondaryBegins = 0;
};

class RasterCapture final {
public:
    RasterCapture()
        : m_device(volkGetLoadedDevice()) {
        try {
            Allocate();
            VkQueryPoolCreateInfo query{};
            query.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            query.queryType = VK_QUERY_TYPE_OCCLUSION;
            query.queryCount = 1;
            Require(vkCreateQueryPool(m_device, &query, nullptr, &m_query));
        } catch (...) {
            Release();
            throw;
        }
        m_createView = vkCreateImageView;
        m_beginRendering = vkCmdBeginRendering;
        m_endRendering = vkCmdEndRendering;
        m_beginCommands = vkBeginCommandBuffer;
        m_drawIndexed = vkCmdDrawIndexed;
        s_active = this;
        vkCreateImageView = CreateView;
        vkCmdBeginRendering = BeginRendering;
        vkCmdEndRendering = EndRendering;
        vkBeginCommandBuffer = BeginCommands;
        vkCmdDrawIndexed = DrawIndexed;
    }

    RasterCapture(const RasterCapture&) = delete;
    RasterCapture& operator=(const RasterCapture&) = delete;
    RasterCapture(RasterCapture&&) = delete;
    RasterCapture& operator=(RasterCapture&&) = delete;

    ~RasterCapture() {
        vkCreateImageView = m_createView;
        vkCmdBeginRendering = m_beginRendering;
        vkCmdEndRendering = m_endRendering;
        vkBeginCommandBuffer = m_beginCommands;
        vkCmdDrawIndexed = m_drawIndexed;
        s_active = nullptr;
        if (m_copied && !m_completed) {
            const VkResult idle = vkDeviceWaitIdle(m_device);
            if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST) {
                std::terminate();
            }
        }
        Release();
    }

    RasterPixels ReadAfterCompletion() {
        m_completed = true;
        if (!m_copied) {
            throw std::runtime_error("No offscreen attachment was copied");
        }
        void* mapped = nullptr;
        Require(vkMapMemory(m_device, m_memory, 0, BYTES, 0, &mapped));
        RasterPixels result;
        try {
            const auto* begin = static_cast<const std::uint8_t*>(mapped);
            result.Bytes.assign(begin, begin + BYTES);
        } catch (...) {
            vkUnmapMemory(m_device, m_memory);
            throw;
        }
        vkUnmapMemory(m_device, m_memory);
        result.SecondaryBegins = m_secondaries.load();
        if (!m_drawObserved.load()) {
            throw std::runtime_error("No offscreen draw was queried");
        }
        Require(vkGetQueryPoolResults(m_device,
                                      m_query,
                                      0,
                                      1,
                                      sizeof(result.Samples),
                                      &result.Samples,
                                      sizeof(result.Samples),
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        return result;
    }

private:
    void Allocate() {
        const VkInstance instance = volkGetLoadedInstance();
        std::uint32_t count = 0;
        Require(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        if (count != 1) {
            throw std::runtime_error("The diagnostic fixture requires one Vulkan physical device");
        }
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        Require(vkEnumeratePhysicalDevices(instance, &count, &physical));
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        VkPhysicalDeviceMemoryProperties memoryProperties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &memoryProperties);

        VkBufferCreateInfo buffer{};
        buffer.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer.size = BYTES;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        Require(vkCreateBuffer(m_device, &buffer, nullptr, &m_buffer));
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(m_device, m_buffer, &requirements);
        constexpr VkMemoryPropertyFlags HOST =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t type = 0; type < memoryProperties.memoryTypeCount; ++type) {
            if ((requirements.memoryTypeBits & (1U << type)) != 0 &&
                (memoryProperties.memoryTypes[type].propertyFlags & HOST) == HOST) {
                VkMemoryAllocateInfo allocation{};
                allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                allocation.allocationSize = requirements.size;
                allocation.memoryTypeIndex = type;
                Require(vkAllocateMemory(m_device, &allocation, nullptr, &m_memory));
                Require(vkBindBufferMemory(m_device, m_buffer, m_memory, 0));
                std::cout << "Offscreen physical device: " << properties.deviceName << '\n';
                return;
            }
        }
        throw std::runtime_error("No coherent staging memory for raster readback");
    }

    void Release() {
        vkDestroyQueryPool(m_device, m_query, nullptr);
        vkDestroyBuffer(m_device, m_buffer, nullptr);
        vkFreeMemory(m_device, m_memory, nullptr);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL BeginCommands(VkCommandBuffer command, const VkCommandBufferBeginInfo* info) {
        const VkResult result = s_active->m_beginCommands(command, info);
        if (result == VK_SUCCESS) {
            if ((info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0) {
                ++s_active->m_secondaries;
            } else {
                vkCmdResetQueryPool(command, s_active->m_query, 0, 1);
            }
        }
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL DrawIndexed(VkCommandBuffer command,
                                                  std::uint32_t count,
                                                  std::uint32_t instances,
                                                  std::uint32_t first,
                                                  std::int32_t offset,
                                                  std::uint32_t instance) {
        const bool query = !s_active->m_drawObserved.exchange(true);
        if (query) {
            vkCmdBeginQuery(command, s_active->m_query, 0, 0);
        }
        s_active->m_drawIndexed(command, count, instances, first, offset, instance);
        if (query) {
            vkCmdEndQuery(command, s_active->m_query, 0);
        }
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CreateView(VkDevice device,
                                                     const VkImageViewCreateInfo* info,
                                                     const VkAllocationCallbacks* allocator,
                                                     VkImageView* view) {
        const VkResult result = s_active->m_createView(device, info, allocator, view);
        if (result == VK_SUCCESS && info->format == VK_FORMAT_R8G8B8A8_UNORM) {
            s_active->m_image = info->image;
            s_active->m_view = *view;
        }
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL BeginRendering(VkCommandBuffer command, const VkRenderingInfo* info) {
        s_active->m_captureScope = info->colorAttachmentCount == 1 && s_active->m_view != VK_NULL_HANDLE &&
                                   info->pColorAttachments[0].imageView == s_active->m_view;
        s_active->m_beginRendering(command, info);
    }

    static VKAPI_ATTR void VKAPI_CALL EndRendering(VkCommandBuffer command) {
        s_active->m_endRendering(command);
        if (s_active->m_captureScope) {
            s_active->Copy(command);
        }
    }

    void Copy(VkCommandBuffer command) {
        VkImageMemoryBarrier2 image{};
        image.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        image.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        image.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        image.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        image.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        image.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        image.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        image.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        image.image = m_image;
        image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependencies{};
        dependencies.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependencies.imageMemoryBarrierCount = 1;
        dependencies.pImageMemoryBarriers = &image;
        vkCmdPipelineBarrier2(command, &dependencies);

        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {SIZE, SIZE, 1};
        vkCmdCopyImageToBuffer(command, m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_buffer, 1, &region);

        VkMemoryBarrier2 host{};
        host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        dependencies.imageMemoryBarrierCount = 0;
        dependencies.memoryBarrierCount = 1;
        dependencies.pMemoryBarriers = &host;
        vkCmdPipelineBarrier2(command, &dependencies);
        m_copied = true;
    }

    inline static RasterCapture* s_active = nullptr;
    VkDevice m_device;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VkDeviceMemory m_memory = VK_NULL_HANDLE;
    VkQueryPool m_query = VK_NULL_HANDLE;
    VkImage m_image = VK_NULL_HANDLE;
    VkImageView m_view = VK_NULL_HANDLE;
    PFN_vkCreateImageView m_createView;
    PFN_vkCmdBeginRendering m_beginRendering;
    PFN_vkCmdEndRendering m_endRendering;
    PFN_vkBeginCommandBuffer m_beginCommands;
    PFN_vkCmdDrawIndexed m_drawIndexed;
    std::atomic_size_t m_secondaries{0};
    std::atomic_bool m_drawObserved{false};
    bool m_captureScope = false;
    bool m_copied = false;
    bool m_completed = false;
};

RasterPixels ReadFace(NWindow::Window& window,
                      NCommon::TaskSystem& tasks,
                      NRenderer::EGraphRecordingMode mode,
                      bool flipped,
                      std::size_t face) {
    const auto format = NGraphics::EPixelFormat::RGBA8_UNORM;
    NRenderer::GraphPresentation presentation{
            window,
            {.RequireValidation = true,
             .ValidationErrorHandler = [](std::string_view message) { ADD_FAILURE() << message; }},
            {mode, &tasks}};
    NModel::Scene scene;
    const auto source = scene.Resources.TryAcquire(scene.Mesh);
    if (!source || (*source)->GetIndices().size() != 36) {
        throw std::runtime_error("Unexpected sample cube mesh");
    }
    const auto mesh = scene.Resources.Request<NResources::MeshData>({"mesh", "readback-face"});
    const auto first = (*source)->GetIndices().begin() + static_cast<std::ptrdiff_t>(face * 6);
    scene.Resources.PublishReady(scene.Resources.BeginLoading(mesh),
                                 std::make_shared<NResources::MeshData>((*source)->GetVertices(),
                                                                        std::vector<std::uint32_t>(first, first + 6),
                                                                        (*source)->GetAttributeMasks()));
    auto pipeline = scene.Pipeline(format);
    if (flipped) {
        pipeline.RasterState.FrontFace = pipeline.RasterState.FrontFace == NGraphics::EFrontFace::COUNTER_CLOCKWISE
                                               ? NGraphics::EFrontFace::CLOCKWISE
                                               : NGraphics::EFrontFace::COUNTER_CLOCKWISE;
    }
    presentation.PrepareImage(scene.Resources, scene.Image);
    presentation.PrepareSampler(scene.Resources, scene.Sampler);
    presentation.PrepareMesh(*scene.Resources.TryAcquire(mesh));
    presentation.PrepareMaterial(*scene.Resources.TryAcquire(scene.Material), std::move(pipeline));
    RasterCapture capture;
    const NRenderer::RenderFrameIdentity frame{.Generation = 1};
    const NRenderer::DrawCommandData draw{
            .ViewId = {},
            .ObjectId = {},
            .WorldTransform = {.Rotation = NMath::AngleAxis(0.5F, {0, 1, 0}) * NMath::AngleAxis(-0.35F, {1, 0, 0})},
            .Mesh = mesh,
            .MeshVersion = scene.Resources.TryAcquire(mesh)->GetVersion(),
            .Material = scene.Material,
            .MaterialVersion = scene.Resources.TryAcquire(scene.Material)->GetVersion(),
            .ViewProjection = NMath::Perspective({1.04719755F, 1.0F, 0.1F, 100.0F}) *
                              NMath::LookAt({0, 0, 4}, {0, 0, 0}, {0, 1, 0}),
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    NGraphics::FrameSubmissionResult submission;
    do {
        submission = presentation.Render(frame, [&](const auto& target) {
            NRenderer::RenderGraphBuilder builder{frame};
            const auto swapchain = builder.ImportSwapchain(target, NRenderer::EResourceUsage::UNDEFINED);
            const auto offscreen = builder.CreateTransientImage(
                    {{SIZE, SIZE, 1},
                     format,
                     NGraphics::ESampleCount::X1,
                     NGraphics::EImageUsage::ColorAttachment | NGraphics::EImageUsage::TransferSource});
            NRenderer::GraphicsPassDescription pass;
            pass.HasSideEffects = true;
            pass.Writes = {{offscreen, NRenderer::EResourceUsage::COLOR_ATTACHMENT_WRITE}};
            pass.ColorAttachments = {{.Resource = offscreen,
                                      .ClearColor = {CLEAR_BYTES[0] / 255.0F,
                                                     CLEAR_BYTES[1] / 255.0F,
                                                     CLEAR_BYTES[2] / 255.0F,
                                                     CLEAR_BYTES[3] / 255.0F}}};
            pass.DrawCommands.assign(193, draw);
            (void)builder.AddGraphicsPass(std::move(pass));
            NRenderer::GraphicsPassDescription present;
            present.Writes = {{swapchain, NRenderer::EResourceUsage::COLOR_ATTACHMENT_WRITE}};
            present.ColorAttachments = {{.Resource = swapchain}};
            (void)builder.AddGraphicsPass(std::move(present));
            return builder.Compile();
        });
        if (submission.Failure) {
            std::rethrow_exception(submission.Failure);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    } while (!submission.Completion.IsValid() && std::chrono::steady_clock::now() < deadline);
    if (!submission.Completion.IsValid()) {
        throw std::runtime_error("Offscreen frame was not submitted");
    }
    while (!presentation.IsCompleted(submission.Completion)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("Offscreen frame did not complete");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return capture.ReadAfterCompletion();
}

TEST(GraphPresentation, OffscreenCubeFacesReadBackWithSerialAndParallelRecording) {
    NWindow::WindowRuntime runtime;
    NWindow::Window window{NWindow::WindowConfig{NWindow::EWindowType::GLFW}};
    NCommon::TaskSystem tasks{3};
    for (const bool flipped: {false, true}) {
        for (const std::size_t face: {0U, 1U}) {
            const auto serial = ReadFace(window, tasks, NRenderer::EGraphRecordingMode::SERIAL, flipped, face);
            const auto parallel = ReadFace(window, tasks, NRenderer::EGraphRecordingMode::PARALLEL, flipped, face);
            EXPECT_EQ(serial.Bytes, parallel.Bytes);
            EXPECT_TRUE(std::equal(CLEAR_BYTES.begin(), CLEAR_BYTES.end(), serial.Bytes.begin()));
            EXPECT_TRUE(std::equal(CLEAR_BYTES.begin(), CLEAR_BYTES.end(), parallel.Bytes.begin()));
            EXPECT_EQ(serial.SecondaryBegins, 0U);
            EXPECT_GT(parallel.SecondaryBegins, 0U);
            std::size_t covered = 0;
            for (std::size_t alpha = 3; alpha < serial.Bytes.size(); alpha += 4) {
                covered += serial.Bytes[alpha] != CLEAR_BYTES[3] ? 1U : 0U;
            }
            std::cout << "Offscreen readback flipped=" << flipped << " face=" << face << " pixels=" << covered
                      << " serial_samples=" << serial.Samples << " parallel_samples=" << parallel.Samples << '\n';
            EXPECT_EQ(serial.Samples > 0, covered > 0);
            EXPECT_EQ(parallel.Samples > 0, covered > 0);
            if (face == (flipped ? 1U : 0U)) {
                EXPECT_GT(covered, 0U);
            } else {
                EXPECT_EQ(covered, 0U);
            }
        }
    }
}

} // namespace

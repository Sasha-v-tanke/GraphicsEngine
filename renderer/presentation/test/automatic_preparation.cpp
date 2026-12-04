#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
#include <vulkan.h>

#include <engine/controller/frame_scheduler.h>
#include <graphics/vulkan/test/wsi_result_override.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>
#include <renderer/extraction.h>
#include <renderer/presentation/presentation.h>
#include <samples/sample_6_textured/scenario.h>

namespace {

using EStatus = NRenderer::EGraphPreparationStatus;
using ESubmissionStatus = NGraphics::EFrameSubmissionStatus;
using NResources::EResourceState;

class SubmissionProbe final {
public:
    SubmissionProbe() {
        Active = this;
        vkGetSemaphoreCounterValue = ReadCounter;
        vkQueueSubmit2 = Submit;
        vkCmdBindVertexBuffers = BindVertex;
        vkCmdBindDescriptorSets = BindDescriptor;
        vkFreeDescriptorSets = FreeDescriptors;
    }

    ~SubmissionProbe() {
        vkGetSemaphoreCounterValue = m_readCounter;
        vkQueueSubmit2 = m_submit;
        vkCmdBindVertexBuffers = m_bindVertex;
        vkCmdBindDescriptorSets = m_bindDescriptor;
        vkFreeDescriptorSets = m_freeDescriptors;
        Active = nullptr;
    }

    void WaitIdle() const {
        ASSERT_NE(Device, VK_NULL_HANDLE);
        ASSERT_EQ(vkDeviceWaitIdle(Device), VK_SUCCESS);
    }

    VkDevice Device = VK_NULL_HANDLE;
    VkSemaphore FrameTimeline = VK_NULL_HANDLE;
    std::uint64_t FrameLimit = std::numeric_limits<std::uint64_t>::max();
    bool DelayUploads = false;
    bool LoseDevice = false;
    std::vector<VkBuffer> VertexBuffers;
    std::vector<VkDescriptorSet> Sets;
    std::vector<VkDescriptorSet> FreedSets;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL ReadCounter(VkDevice device, VkSemaphore semaphore, std::uint64_t* value) {
        Active->Device = device;
        const VkResult result = Active->m_readCounter(device, semaphore, value);
        if (result == VK_SUCCESS) {
            if (semaphore == Active->FrameTimeline) {
                *value = std::min(*value, Active->FrameLimit);
            } else if (Active->DelayUploads) {
                *value = 0;
            }
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue,
                                                 std::uint32_t count,
                                                 const VkSubmitInfo2* submits,
                                                 VkFence fence) {
        for (std::uint32_t index = 0; index < count; ++index) {
            const VkSubmitInfo2& submit = submits[index];
            if (submit.waitSemaphoreInfoCount == 0) {
                continue;
            }
            for (std::uint32_t signal = 0; signal < submit.signalSemaphoreInfoCount; ++signal) {
                if (submit.pSignalSemaphoreInfos[signal].value != 0) {
                    Active->FrameTimeline = submit.pSignalSemaphoreInfos[signal].semaphore;
                }
            }
            if (Active->LoseDevice) {
                return VK_ERROR_DEVICE_LOST;
            }
        }
        return Active->m_submit(queue, count, submits, fence);
    }

    static VKAPI_ATTR void VKAPI_CALL BindVertex(VkCommandBuffer command,
                                                 std::uint32_t first,
                                                 std::uint32_t count,
                                                 const VkBuffer* buffers,
                                                 const VkDeviceSize* offsets) {
        Active->VertexBuffers.push_back(buffers[0]);
        Active->m_bindVertex(command, first, count, buffers, offsets);
    }

    static VKAPI_ATTR void VKAPI_CALL BindDescriptor(VkCommandBuffer command,
                                                     VkPipelineBindPoint binding,
                                                     VkPipelineLayout layout,
                                                     std::uint32_t first,
                                                     std::uint32_t count,
                                                     const VkDescriptorSet* sets,
                                                     std::uint32_t offsetCount,
                                                     const std::uint32_t* offsets) {
        Active->Sets.push_back(sets[0]);
        Active->m_bindDescriptor(command, binding, layout, first, count, sets, offsetCount, offsets);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL FreeDescriptors(VkDevice device,
                                                          VkDescriptorPool pool,
                                                          std::uint32_t count,
                                                          const VkDescriptorSet* sets) {
        Active->FreedSets.insert(Active->FreedSets.end(), sets, sets + count);
        return Active->m_freeDescriptors(device, pool, count, sets);
    }

private:
    inline static SubmissionProbe* Active = nullptr;
    PFN_vkGetSemaphoreCounterValue m_readCounter = vkGetSemaphoreCounterValue;
    PFN_vkQueueSubmit2 m_submit = vkQueueSubmit2;
    PFN_vkCmdBindVertexBuffers m_bindVertex = vkCmdBindVertexBuffers;
    PFN_vkCmdBindDescriptorSets m_bindDescriptor = vkCmdBindDescriptorSets;
    PFN_vkFreeDescriptorSets m_freeDescriptors = vkFreeDescriptorSets;
};

void AddObject(NEcs::World& world, const NTextured::Scene& shared) {
    const NEcs::Entity entity = world.CreateEntity();
    world.AddComponent<NRenderer::TransformComponent>(entity);
    world.AddComponent<NRenderer::RenderableComponent>(entity,
                                                       NRenderer::RenderableComponent{shared.Mesh, shared.Material});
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
        : Pipeline(Shared.Pipeline(NGraphics::EPixelFormat::RGBA8_UNORM)) {
        for (const NGraphics::Shader& shader: Pipeline.Shaders) {
            Shaders.push_back(shader.GetArtifactResource());
        }
        Pipeline.Shaders.clear();
        AddObject(Other, Shared);
    }

    NRenderer::GraphPipelineProvider GetProvider() {
        return {
                .ResolveShaders = [this](const NResources::ResourceIdentity&)
                        -> std::optional<std::vector<NResources::ResourceHandle<NResources::ShaderArtifact>>> {
                    ++ProviderCalls;
                    EXPECT_FALSE(NCommon::TaskSystem::IsCurrentThreadWorker());
                    return Shaders;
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
                            NGraphics::GraphicsPipelineDescriptor result = Pipeline;
                            result.ColorAttachmentFormats = {format};
                            result.Samples = samples;
                            for (const NRenderer::GraphShaderSnapshot& shader: snapshots) {
                                result.Shaders.emplace_back(Shared.Resources, shader.Lease.GetResource());
                            }
                            return result;
                        },
        };
    }

    void ReplaceShader() {
        const auto handle = Shaders.front();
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
    NGraphics::GraphicsPipelineDescriptor Pipeline;
    std::vector<NResources::ResourceHandle<NResources::ShaderArtifact>> Shaders;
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

        const auto missing = submit(shared.World);
        ASSERT_EQ(missing.Diagnostics.size(), 1U);
        EXPECT_EQ(missing.Diagnostics.front().Status, EStatus::DEPENDENCY_UNAVAILABLE);
        EXPECT_EQ(missing.Diagnostics.front().Dependency.Identity, imageIdentity);
        EXPECT_EQ(missing.Diagnostics.front().Policy, NRenderer::EResourceReadinessPolicy::SKIP_OBJECT);
        EXPECT_TRUE(probe.Sets.empty());

        shared.Image = resources.Request<NResources::ImageData>(imageIdentity);
        resources.Fail(resources.BeginLoading(shared.Image), {NCommon::EError::IO_ERROR, "delayed image"});
        const auto failed = submit(shared.World);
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
        const auto delayed = submit(shared.World);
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

        const auto first = submit(shared.World);
        ASSERT_TRUE(first.Diagnostics.empty());
        ASSERT_EQ(probe.Sets.size(), 1U);
        VkDescriptorSet const original = probe.Sets.back();
        VkBuffer const mesh = probe.VertexBuffers.back();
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
        VkDescriptorSet const imageSet = probe.Sets.back();

        NGraphics::SamplerDescriptor changedSampler;
        changedSampler.MinFilter = NGraphics::ESamplerFilter::Nearest;
        Unload(resources, shared.Sampler);
        resources.PublishReady(resources.BeginLoading(shared.Sampler),
                               std::make_shared<NGraphics::SamplerDescriptor>(changedSampler));
        const auto withSampler = submit(shared.World);
        ASSERT_TRUE(withSampler.Diagnostics.empty());
        EXPECT_NE(probe.Sets.back(), imageSet);
        EXPECT_TRUE(oldImage.expired());
        EXPECT_TRUE(std::ranges::contains(probe.FreedSets, original));
        VkDescriptorSet const samplerSet = probe.Sets.back();
        probe.WaitIdle();
        probe.FrameLimit = replacementPending.Submission.Completion.GetValue();

        scene.ReplaceDuringDescribe = true;
        const auto changedShader = submit(shared.World);
        ASSERT_EQ(changedShader.Diagnostics.size(), 1U);
        EXPECT_EQ(changedShader.Diagnostics.front().Status, EStatus::DEPENDENCY_CHANGED);
        EXPECT_EQ(probe.Sets.back(), samplerSet);
        probe.WaitIdle();
        probe.FrameLimit = replacement.Submission.Completion.GetValue();

        const std::size_t drawsBefore = probe.Sets.size();
        const auto variants = submit(shared.World, true);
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
        const auto& world = frames.Capture(scene.Shared.World, scene.Shared.Resources);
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

} // namespace

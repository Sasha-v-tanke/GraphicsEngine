#include "presentation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <expected>
#include <iterator>
#include <limits>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <graphics/backend/completion_access.h>
#include <graphics/backend/submission_uses.h>
#include <graphics/pipeline_key.h>
#include <graphics/vulkan/clear_present_path.h>
#include <graphics/vulkan/descriptor_manager.h>
#include <graphics/vulkan/glfw_surface.h>
#include <graphics/vulkan/memory/memory.h>
#include <graphics/vulkan/pipeline/pipeline_manager.h>
#include <graphics/vulkan/resource_conversion.h>
#include <graphics/vulkan/transfer/upload_manager.h>
#include <lib/common/error/exception.h>
#include <lib/common/wrapper/non_transferable.h>
#include <math/transform.h>
#include <renderer/execution_validation.h>
#include <renderer/presentation/graph_state.h>
#include <renderer/presentation/standard_pipeline.h>
#include <renderer/recording_plan.h>

namespace NRenderer {
namespace NInternal {
class GraphDescriptorAccess final {
public:
    static std::shared_ptr<const NVulkan::VulkanDescriptorSetLease>
    Allocate(NVulkan::VulkanDescriptorManager& manager, const NVulkan::VulkanDescriptorRequest& request) {
        return manager.AllocateTransient(request);
    }
};
} // namespace NInternal

namespace {

[[noreturn]] void Invalid(std::string_view message) {
    GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "{}", message);
}

NVulkan::VulkanInstanceConfig InstanceConfig(const NGraphics::PresentationConfig& config) {
    if (config.MaxActiveFrames == 0 || config.MaxActiveFrames > std::numeric_limits<std::uint32_t>::max())
        Invalid("Invalid active frame count");
    NVulkan::VulkanInstanceConfig result{};
    result.RequiredExtensions = NVulkan::NGlfw::GetRequiredInstanceExtensions();
    result.ValidationMode = config.RequireValidation ? NVulkan::EValidationMode::Required
                                                     : NVulkan::EValidationMode::EnabledIfAvailable;
    result.EnableDebugUtils = true;
    result.DebugMessageHandler = [handler = config.ValidationErrorHandler](const NVulkan::VulkanDebugMessage& message) {
        if (handler && (message.Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0)
            handler(message.Message);
    };
    return result;
}

NCommon::TaskSystem* RecordingExecutor(GraphRecordingConfig config) {
    switch (config.Mode) {
    case EGraphRecordingMode::SERIAL:
        return nullptr;
    case EGraphRecordingMode::PARALLEL:
        if (config.Executor != nullptr) {
            return config.Executor;
        }
        Invalid("Parallel recording requires an external TaskSystem");
    }
    Invalid("Invalid graph recording mode");
}

NGraphics::EPixelFormat ColorFormat(VkFormat format) {
    constexpr std::array formats{
            std::pair{VK_FORMAT_B8G8R8A8_SRGB, NGraphics::EPixelFormat::BGRA8_SRGB},
            std::pair{VK_FORMAT_B8G8R8A8_UNORM, NGraphics::EPixelFormat::BGRA8_UNORM},
            std::pair{VK_FORMAT_R8G8B8A8_SRGB, NGraphics::EPixelFormat::RGBA8_SRGB},
            std::pair{VK_FORMAT_R8G8B8A8_UNORM, NGraphics::EPixelFormat::RGBA8_UNORM},
    };
    for (const auto& [native, neutral]: formats) {
        if (native == format)
            return neutral;
    }
    GRAPHICS_ENGINE_THROW(NCommon::EError::UNSUPPORTED, "Unsupported presentation format");
}

VkFormat VulkanColorFormat(NGraphics::EPixelFormat format) {
    switch (format) {
    case NGraphics::EPixelFormat::RGBA8_UNORM:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case NGraphics::EPixelFormat::BGRA8_UNORM:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case NGraphics::EPixelFormat::RGBA8_SRGB:
        return VK_FORMAT_R8G8B8A8_SRGB;
    case NGraphics::EPixelFormat::BGRA8_SRGB:
        return VK_FORMAT_B8G8R8A8_SRGB;
    default:
        Invalid("Unsupported secondary color format");
    }
}

VkAttachmentLoadOp Load(EAttachmentLoad load) {
    switch (load) {
    case EAttachmentLoad::LOAD:
        return VK_ATTACHMENT_LOAD_OP_LOAD;
    case EAttachmentLoad::CLEAR:
        return VK_ATTACHMENT_LOAD_OP_CLEAR;
    case EAttachmentLoad::DISCARD:
        return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    Invalid("Invalid attachment load operation");
}
VkAttachmentStoreOp Store(EAttachmentStore store) {
    switch (store) {
    case EAttachmentStore::STORE:
        return VK_ATTACHMENT_STORE_OP_STORE;
    case EAttachmentStore::DISCARD:
        return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    Invalid("Invalid attachment store operation");
}

void Check(VkResult result) {
    if (result != VK_SUCCESS) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "Vulkan graph recording failed: {}",
                              static_cast<int>(result));
    }
}
template<typename T>
struct ResourceVersion {
    NResources::ResourceIdentity Identity;
    NResources::ResourceHandle<T> Handle;
    std::uint64_t Version = 0;

    friend bool operator==(const ResourceVersion&, const ResourceVersion&) = default;
};

template<typename T>
ResourceVersion<T> GetVersion(const NResources::ResourceIdentity& identity, const NResources::ResourceLease<T>& lease) {
    return {identity, lease.GetResource(), lease.GetVersion()};
}

template<typename T>
bool IsCurrent(const NResources::ResourceManager& resources, const ResourceVersion<T>& version) {
    const NResources::ResourceObservation<T> observed = resources.Observe(version.Handle);
    return observed.Lease && observed.Lease->GetVersion() == version.Version &&
           observed.Status.Identity == version.Identity;
}

template<typename T>
const NResources::ResourceIdentity* BindingIdentity(const NGraphics::MaterialBinding& binding);

template<>
const NResources::ResourceIdentity* BindingIdentity<NResources::ImageData>(const NGraphics::MaterialBinding& binding) {
    switch (binding.Type) {
    case NGraphics::EMaterialBindingType::SampledImage:
        return &binding.Image.Resource;
    case NGraphics::EMaterialBindingType::CombinedImageSampler:
        return &binding.CombinedImageSampler.Image;
    default:
        return nullptr;
    }
}

template<>
const NResources::ResourceIdentity*
BindingIdentity<NGraphics::SamplerDescriptor>(const NGraphics::MaterialBinding& binding) {
    switch (binding.Type) {
    case NGraphics::EMaterialBindingType::Sampler:
        return &binding.Sampler.Resource;
    case NGraphics::EMaterialBindingType::CombinedImageSampler:
        return &binding.CombinedImageSampler.Sampler;
    default:
        return nullptr;
    }
}

VkImageAspectFlags AttachmentAspect(NGraphics::EPixelFormat format) {
    return format == NGraphics::EPixelFormat::D32_FLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

NGraphics::EImageFormat TransientFormat(NGraphics::EPixelFormat format) {
    switch (format) {
    case NGraphics::EPixelFormat::RGBA8_UNORM:
        return NGraphics::EImageFormat::RGBA8_UNORM;
    case NGraphics::EPixelFormat::BGRA8_UNORM:
        return NGraphics::EImageFormat::BGRA8_UNORM;
    case NGraphics::EPixelFormat::D32_FLOAT:
        return NGraphics::EImageFormat::D32_FLOAT;
    default:
        Invalid("Unsupported transient attachment format");
    }
}

// The graph has already validated its attachment declarations and resolved the native views.
class GraphRenderingScope final: public NCommon::NonTransferable {
public:
    GraphRenderingScope(VkCommandBuffer command,
                        VkExtent2D extent,
                        const VkRenderingAttachmentInfo& color,
                        const VkRenderingAttachmentInfo* depth,
                        bool secondary)
        : m_command(command) {
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        if (secondary) {
            rendering.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
        }
        rendering.renderArea.extent = extent;
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        rendering.pDepthAttachment = depth;
        vkCmdBeginRendering(command, &rendering);
    }

    ~GraphRenderingScope() {
        vkCmdEndRendering(m_command);
    }

private:
    VkCommandBuffer m_command;
};

bool SupportsMaterial(const NGraphics::GraphicsPipelineDescriptor& pipeline) {
    return (pipeline.VertexPushConstantBytes == 0 || pipeline.VertexPushConstantBytes == 64) &&
           pipeline.Samples == NGraphics::ESampleCount::X1 &&
           pipeline.Topology == NGraphics::EPrimitiveTopology::TRIANGLE_LIST &&
           pipeline.VertexLayout.Bindings ==
                   std::vector<NGraphics::VertexBindingDescriptor>{
                           {0, sizeof(NResources::MeshVertex), NGraphics::EVertexInputRate::VERTEX}};
}
} // namespace

struct GraphPresentation::Preparation {
    const RenderWorld& World;
    NResources::ResourceManager& Resources;
    const GraphPipelineProvider& Pipelines;
    std::vector<GraphPreparationDiagnostic>& Diagnostics;
    bool StandardLayout = false;
};

class GraphPresentation::Impl {
public:
    Impl(NWindow::Window& window, const NGraphics::PresentationConfig& config, GraphRecordingConfig recording)
        : Executor(RecordingExecutor(recording))
        , Instance(InstanceConfig(config))
        , Surface(Instance, window)
        , Physical(NVulkan::SelectVulkanPhysicalDevice(Instance, Surface.GetHandle()))
        , Device(Physical)
        , Memory(Instance.GetHandle(), Physical.Handle, Device, States)
        , UploadSubmissions(Device)
        , Uploads(Device, Memory, UploadSubmissions, States)
        , Pipelines(std::make_shared<NVulkan::VulkanPipelineManager>(Device, Physical))
        , Descriptors(
                  std::make_shared<NVulkan::VulkanDescriptorManager>(Device.GetHandle(), Device.GetDescriptorLimits()))
        , Transients(config.MaxActiveFrames)
        , Swapchain(Device, Physical, Surface.GetHandle(), window.GetFramebufferSize())
        , Path(Executor ? NVulkan::VulkanClearPresentPath(Device, Swapchain, config.MaxActiveFrames, *Executor)
                        : NVulkan::VulkanClearPresentPath(Device, Swapchain, config.MaxActiveFrames))
        , MaxFrames(config.MaxActiveFrames) {
    }

    struct Mesh {
        ResourceVersion<NResources::MeshData> Revision;
        NResources::ResourceUseRecord Payload;
        std::shared_ptr<const void> SourceGpu;
        std::uint32_t IndexCount;
        NVulkan::VulkanBufferAllocation Vertices;
        NVulkan::VulkanBufferAllocation Indices;
        bool Explicit = false;
        std::uint64_t LastUse = 0;
    };
    struct Image {
        VkDevice Device = VK_NULL_HANDLE;
        ResourceVersion<NResources::ImageData> Revision;
        NResources::ResourceLease<NResources::ImageData> Lease;
        NVulkan::VulkanImageAllocation Allocation;
        VkImageView View = VK_NULL_HANDLE;
        NVulkan::VulkanQueueCompletion Upload;
        bool Explicit = false;
        std::uint64_t LastUse = 0;
        ~Image() {
            vkDestroyImageView(Device, View, nullptr);
        }
    };
    struct Sampler {
        VkDevice Device = VK_NULL_HANDLE;
        ResourceVersion<NGraphics::SamplerDescriptor> Revision;
        NResources::ResourceLease<NGraphics::SamplerDescriptor> Lease;
        VkSampler Handle = VK_NULL_HANDLE;
        bool Explicit = false;
        std::uint64_t LastUse = 0;
        ~Sampler() {
            vkDestroySampler(Device, Handle, nullptr);
        }
    };

    struct BindingVersion {
        std::uint32_t Binding;
        std::optional<ResourceVersion<NResources::ImageData>> Image;
        std::optional<ResourceVersion<NGraphics::SamplerDescriptor>> Sampler;

        friend bool operator==(const BindingVersion&, const BindingVersion&) = default;
    };

    struct ShaderVersion {
        NResources::EShaderStage Stage;
        ResourceVersion<NResources::ShaderArtifact> Revision;

        friend bool operator==(const ShaderVersion&, const ShaderVersion&) = default;
    };

    struct DependencyVersions {
        std::vector<ShaderVersion> Shaders;
        std::vector<BindingVersion> Bindings;

        friend bool operator==(const DependencyVersions&, const DependencyVersions&) = default;
    };

    struct Material {
        ResourceVersion<NGraphics::Material> Revision;
        NResources::ResourceUseRecord Payload;
        std::shared_ptr<const void> SourceGpu;
        NGraphics::PipelineKey Key;
        const NVulkan::VulkanGraphicsPipeline* Pipeline = nullptr;
        NVulkan::VulkanDescriptorSetLease Descriptor = {};
        NGraphics::NBackend::SubmissionUseSet BindingOwners = {};
        std::shared_ptr<const NVulkan::VulkanGraphicsPipeline> PipelineOwner = {};
        std::shared_ptr<const NVulkan::VulkanDescriptorSetLease> DescriptorOwner = {};
        std::vector<GraphShaderSnapshot> Shaders = {};
        std::optional<DependencyVersions> Dependencies = {};
        std::uint64_t LastUse = 0;
    };

    struct RenderObjectIdHash {
        std::size_t operator()(RenderObjectId object) const noexcept {
            return std::hash<std::size_t>{}(object.Index) ^ (std::hash<std::uint64_t>{}(object.Generation) << 1U);
        }
    };

    struct ResolvedDraw {
        std::shared_ptr<const Mesh> Geometry;
        std::shared_ptr<const Material> Surface;
    };

    using ResolvedDraws = std::unordered_map<const DrawCommandData*, ResolvedDraw>;

    // Path drains before asset destruction. Uploads separately owns staging and
    // destination allocations until its own submission timeline completes.
    NCommon::TaskSystem* Executor;
    NVulkan::VulkanInstance Instance;
    NVulkan::NGlfw::VulkanSurface Surface;
    NVulkan::VulkanPhysicalDeviceSelection Physical;
    NVulkan::VulkanDevice Device;
    NVulkan::VulkanResourceStateTracker States;
    NVulkan::VulkanMemoryAllocator Memory;
    NVulkan::VulkanSubmissionManager UploadSubmissions;
    NVulkan::VulkanUploadManager Uploads;
    std::shared_ptr<NVulkan::VulkanPipelineManager> Pipelines;
    std::shared_ptr<NVulkan::VulkanDescriptorManager> Descriptors;
    std::vector<std::shared_ptr<Image>> Images;
    std::vector<std::shared_ptr<Sampler>> Samplers;
    std::vector<std::shared_ptr<Mesh>> Meshes;
    std::vector<std::shared_ptr<Material>> Materials;
    struct TransientImage {
        VkDevice Device = VK_NULL_HANDLE;
        GraphImageDescription Description;
        NVulkan::VulkanImageAllocation Allocation;
        VkImageView View = VK_NULL_HANDLE;
        ~TransientImage() {
            vkDestroyImageView(Device, View, nullptr);
        }
    };
    // Each ring slot is reused only after Path observes its exact GPU completion.
    // Shared use records also retain replaced allocations across failed present.
    std::vector<std::vector<std::shared_ptr<TransientImage>>> Transients;
    NVulkan::VulkanSwapchain Swapchain;
    NVulkan::VulkanClearPresentPath Path;
    std::size_t MaxFrames;
    std::uint64_t TargetIdentity = 0;
    std::uint64_t NextFrame = 0;
    const std::thread::id Thread = std::this_thread::get_id();
    void CheckThread() const {
        if (Thread != std::this_thread::get_id() || NCommon::TaskSystem::IsCurrentThreadWorker()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Graph presentation requires its owning thread");
        }
    }

    [[nodiscard]] ResolvedDraw FindExplicitDraw(const DrawCommandData& draw) const {
        const auto mesh = std::ranges::find_if(Meshes, [&](const auto& entry) {
            return entry->Explicit && entry->Revision.Handle == draw.Mesh &&
                   entry->Revision.Version == draw.MeshVersion;
        });
        const auto material = std::ranges::find_if(Materials, [&](const auto& entry) {
            return !entry->Dependencies && entry->Revision.Handle == draw.Material &&
                   entry->Revision.Version == draw.MaterialVersion;
        });
        if (mesh == Meshes.end() || material == Materials.end()) {
            Invalid("Draw mesh or material version was not explicitly prepared");
        }
        return {*mesh, *material};
    }

    std::shared_ptr<Mesh> PrepareMesh(const NResources::ResourceLease<NResources::MeshData>& mesh,
                                      const NResources::ResourceIdentity& identity);
    std::shared_ptr<Image> PrepareImage(const NResources::ResourceIdentity& identity,
                                        NResources::ResourceLease<NResources::ImageData> lease,
                                        bool explicitPreparation);
    std::shared_ptr<Sampler> PrepareSampler(const NResources::ResourceIdentity& identity,
                                            NResources::ResourceLease<NGraphics::SamplerDescriptor> lease,
                                            bool explicitPreparation);

    template<typename FindImage, typename FindSampler>
    static std::vector<NVulkan::VulkanResolvedMaterialBinding>
    ResolveBindings(const NGraphics::Material& material,
                    FindImage&& findImage,
                    FindSampler&& findSampler,
                    NGraphics::NBackend::SubmissionUseSet& owners) {
        std::vector<NVulkan::VulkanResolvedMaterialBinding> resolvedMaterialBindings;
        resolvedMaterialBindings.reserve(material.GetBindings().size());
        for (const NGraphics::MaterialBinding& binding: material.GetBindings()) {
            NVulkan::VulkanResolvedMaterialBinding resolved{};
            resolved.Material = binding;
            if (binding.Type == NGraphics::EMaterialBindingType::UniformBuffer ||
                binding.Type == NGraphics::EMaterialBindingType::StorageBuffer) {
                Invalid("Graph presentation does not prepare material buffers yet");
            }
            if (const auto* identity = BindingIdentity<NResources::ImageData>(binding)) {
                const std::shared_ptr<Image>& image = findImage(binding.Binding, *identity);
                resolved.Image = {image->View, image->Revision.Version};
                owners.push_back(image);
            }
            if (const auto* identity = BindingIdentity<NGraphics::SamplerDescriptor>(binding)) {
                const std::shared_ptr<Sampler>& sampler = findSampler(binding.Binding, *identity);
                resolved.Sampler = {sampler->Handle, sampler->Revision.Version};
                owners.push_back(sampler);
            }
            resolvedMaterialBindings.push_back(std::move(resolved));
        }
        return resolvedMaterialBindings;
    }

    struct MaterialSelection {
        std::shared_ptr<Material> Surface = {};
        EGraphPreparationStatus Status = EGraphPreparationStatus::UNSUPPORTED;
        NResources::ResourceStatus Dependency = {};
    };

    struct BindingSnapshot {
        const NGraphics::MaterialBinding* Binding;
        NResources::ResourceLease<NResources::ImageData> Image = {};
        NResources::ResourceLease<NGraphics::SamplerDescriptor> Sampler = {};
    };

    struct MaterialSnapshot {
        DependencyVersions Versions;
        std::vector<GraphShaderSnapshot> Shaders;
        std::vector<BindingSnapshot> Bindings;
    };

    static std::expected<MaterialSnapshot, MaterialSelection>
    CaptureDependencies(const NResources::ResourceIdentity& pipelineIdentity,
                        const NGraphics::Material& material,
                        Preparation& preparation);
    static bool DependenciesAreCurrent(const NResources::ResourceManager& resources,
                                       const DependencyVersions& versions);
    static std::expected<NGraphics::GraphicsPipelineDescriptor, MaterialSelection>
    DescribePipeline(const NGraphics::Material& material,
                     const NInternal::GraphAttachmentFormats& attachments,
                     const Preparation& preparation,
                     const MaterialSnapshot& snapshot);
    std::shared_ptr<Material> PrepareMaterialBundle(const RenderObject& object,
                                                    const ResourceVersion<NGraphics::Material>& revision,
                                                    NGraphics::PipelineKey key,
                                                    MaterialSnapshot& snapshot);
    void PublishMaterial(const std::shared_ptr<Material>& entry, DependencyVersions versions);

    MaterialSelection PrepareAutomaticMaterial(const RenderObject& object,
                                               const NInternal::GraphAttachmentFormats& attachments,
                                               Preparation& preparation);
    void CollectUnusedAssets();

    std::shared_ptr<TransientImage>
    AcquireTransient(std::size_t slot, std::size_t allocation, const GraphImageDescription& description) {
        auto& pool = Transients.at(slot);
        if (allocation >= pool.size()) {
            pool.resize(allocation + 1);
        }
        auto& cached = pool[allocation];
        if (cached && cached->Description.Extent.Width == description.Extent.Width &&
            cached->Description.Extent.Height == description.Extent.Height &&
            cached->Description.Format == description.Format && cached->Description.Usage == description.Usage) {
            return cached;
        }
        auto created = std::make_shared<TransientImage>();
        created->Device = Device.GetHandle();
        created->Description = description;
        const NGraphics::ImageDescriptor image{.Extent = description.Extent,
                                               .Format = TransientFormat(description.Format),
                                               .Usage = description.Usage,
                                               .Access = NGraphics::EImageAccess::GpuRead |
                                                         NGraphics::EImageAccess::GpuWrite,
                                               .Lifetime = NGraphics::EImageLifetime::FrameLocal};
        created->Allocation = NVulkan::CreateVulkanImage(Memory, image);
        const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                         .pNext = nullptr,
                                         .flags = 0,
                                         .image = created->Allocation.GetImage(),
                                         .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                         .format = NVulkan::ToVulkanFormat(image.Format),
                                         .components = {},
                                         .subresourceRange = {AttachmentAspect(description.Format), 0, 1, 0, 1}};
        Check(vkCreateImageView(Device.GetHandle(), &view, nullptr, &created->View));
        cached = created;
        return created;
    }

    static void RecordDraws(VkCommandBuffer command,
                            VkExtent2D renderExtent,
                            std::span<const DrawCommandData> draws,
                            const ResolvedDraws& resolved) {
        const VkViewport viewport{0,
                                  0,
                                  static_cast<float>(renderExtent.width),
                                  static_cast<float>(renderExtent.height),
                                  0,
                                  1};
        const VkRect2D scissor{.offset = {}, .extent = renderExtent};
        vkCmdSetViewport(command, 0, 1, &viewport);
        vkCmdSetScissor(command, 0, 1, &scissor);
        for (const DrawCommandData& draw: draws) {
            const auto found = resolved.find(&draw);
            if (found == resolved.end()) {
                continue;
            }
            const Mesh& mesh = *found->second.Geometry;
            const Material& material = *found->second.Surface;
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, material.Pipeline->GetHandle());
            if (material.Descriptor.IsValid()) {
                VkDescriptorSet set = material.Descriptor.GetSet();
                vkCmdBindDescriptorSets(command,
                                        VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        material.Pipeline->GetLayout(),
                                        0,
                                        1,
                                        &set,
                                        0,
                                        nullptr);
            }
            VkBuffer vertex = mesh.Vertices.GetBuffer();
            const VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(command, 0, 1, &vertex, &offset);
            vkCmdBindIndexBuffer(command, mesh.Indices.GetBuffer(), 0, VK_INDEX_TYPE_UINT32);
            if (material.Key.GetDescriptor().VertexPushConstantBytes != 0) {
                auto transform = draw.ViewProjection *
                                 draw.ResolvedWorldTransform.value_or(NMath::ComposeTransform(draw.WorldTransform));
                // Engine clip space is Y-up; Vulkan uses a positive-height framebuffer viewport.
                for (std::size_t column = 0; column < 4; ++column) {
                    transform(1, column) = -transform(1, column);
                }
                vkCmdPushConstants(command,
                                   material.Pipeline->GetLayout(),
                                   VK_SHADER_STAGE_VERTEX_BIT,
                                   0,
                                   64,
                                   transform.GetValues().data());
            }
            vkCmdDrawIndexed(command, mesh.IndexCount, 1, 0, 0, 0);
        }
    }

    struct RecordingChunk {
        GraphRecordingRange Range;
        bool Secondary = false;
        VkCommandBuffer Command = VK_NULL_HANDLE;
    };

    std::vector<RecordingChunk>
    RecordSecondaries(const CompiledGraph& graph, RenderFrameIdentity frame, const ResolvedDraws& resolved) {
        if (Executor == nullptr) {
            return {};
        }
        std::vector<RecordingChunk> chunks;
        for (const GraphRecordingRange& range:
             NInternal::PlanRecordingChunks(graph.GetRecordingRanges(), Executor->GetWorkerCount())) {
            // One compiler range (up to 64 draws) is cheaper inline. A pass is either entirely
            // inline or entirely secondary: Vulkan 1.3 does not mix the two rendering contents.
            chunks.push_back({range, graph.GetPasses()[range.PassIndex].Description.DrawCommands.size() > 64});
        }
        const std::size_t workCount = static_cast<std::size_t>(
                std::ranges::count_if(chunks, [](const RecordingChunk& chunk) { return chunk.Secondary; }));
        if (workCount == 0) {
            return chunks;
        }
        std::atomic_size_t next{0};
        const NCommon::TaskGroupHandle group = Executor->CreateTaskGroup();
        try {
            for (std::size_t worker = 0; worker < std::min(Executor->GetWorkerCount(), workCount); ++worker) {
                Executor->SubmitToGroup(
                        group,
                        [this, &graph, frame, &resolved, &chunks, &next](NCommon::TaskContext& task) {
                            Path.WithWorkerContext(
                                    {frame.ApplicationFrameIndex, frame.FrameSlotIndex},
                                    task,
                                    [&](NVulkan::VulkanWorkerContext& context) {
                                        for (;;) {
                                            const std::size_t index = next.fetch_add(1, std::memory_order_relaxed);
                                            if (index >= chunks.size()) {
                                                return;
                                            }
                                            RecordingChunk& chunk = chunks[index];
                                            if (!chunk.Secondary) {
                                                continue;
                                            }
                                            if (task.IsGroupCancellationRequested()) {
                                                return;
                                            }
                                            const auto& pass = graph.GetPasses()[chunk.Range.PassIndex].Description;
                                            const auto& image = graph.GetResource(pass.ColorAttachments[0].Resource)
                                                                        .ImageDescription;
                                            const VkFormat format = VulkanColorFormat(image.Format);
                                            const VkCommandBufferInheritanceRenderingInfo rendering{
                                                    .sType =
                                                            VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
                                                    .pNext = nullptr,
                                                    .flags = 0,
                                                    .viewMask = 0,
                                                    .colorAttachmentCount = 1,
                                                    .pColorAttachmentFormats = &format,
                                                    .depthAttachmentFormat = pass.DepthAttachment ? VK_FORMAT_D32_SFLOAT
                                                                                                  : VK_FORMAT_UNDEFINED,
                                                    .stencilAttachmentFormat = VK_FORMAT_UNDEFINED,
                                                    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
                                            };
                                            const VkCommandBufferInheritanceInfo inheritance{
                                                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
                                                    .pNext = &rendering,
                                                    .renderPass = VK_NULL_HANDLE,
                                                    .subpass = 0,
                                                    .framebuffer = VK_NULL_HANDLE,
                                                    .occlusionQueryEnable = VK_FALSE,
                                                    .queryFlags = 0,
                                                    .pipelineStatistics = 0,
                                            };
                                            const VkCommandBufferBeginInfo begin{
                                                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                    .pNext = nullptr,
                                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT |
                                                             VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                                    .pInheritanceInfo = &inheritance,
                                            };
                                            VkCommandBuffer commands = context.AcquireSecondaryCommandBuffer();
                                            Check(vkBeginCommandBuffer(commands, &begin));
                                            RecordDraws(commands,
                                                        {image.Extent.Width, image.Extent.Height},
                                                        std::span{pass.DrawCommands}.subspan(chunk.Range.FirstDraw,
                                                                                             chunk.Range.DrawCount),
                                                        resolved);
                                            Check(vkEndCommandBuffer(commands));
                                            chunk.Command = commands;
                                        }
                                    });
                        });
            }
            Executor->SealGroup(group);
        } catch (...) {
            // Submission may fail after siblings have started borrowing pools/graph storage.
            // Cancel + join on the host before stack unwinding releases any recording inputs.
            Executor->CancelGroup(group);
            Executor->WaitGroup(group);
            throw;
        }
        Executor->WaitGroup(group);
        if (Executor->GetGroupStatus(group) != NCommon::ETaskGroupStatus::COMPLETED) {
            const auto error = Executor->GetGroupError(group);
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "Secondary recording failed: {}",
                                  error ? error->Message : "cancelled");
        }
        return chunks;
    }

    void Record(VkCommandBuffer command,
                VkImage image,
                VkImageView view,
                const NVulkan::VulkanSwapchainPlan& plan,
                RenderFrameIdentity frame,
                const BuildGraph& build,
                Preparation* preparation,
                NGraphics::NBackend::SubmissionUseSet& uses) {
        auto target = std::make_shared<SwapchainGraphTarget>(
                ++TargetIdentity,
                GraphImageDescription{{plan.Extent.width, plan.Extent.height, 1},
                                      ColorFormat(plan.SurfaceFormat.format),
                                      NGraphics::ESampleCount::X1,
                                      NGraphics::ImageUsage(NGraphics::EImageUsage::ColorAttachment)});
        struct InvalidateTarget {
            SwapchainGraphTarget& Target;
            ~InvalidateTarget() {
                Target.Invalidate();
            }
        } invalidate{*target};
        const auto graph = build(target);
        struct MaterialChoice {
            NResources::ResourceHandle<NGraphics::Material> Handle;
            std::uint64_t Version;
            NInternal::GraphAttachmentFormats Attachments;
            MaterialSelection Selection;
        };
        std::vector<MaterialChoice> choices;
        ResolvedDraws resolved;
        std::unordered_set<const void*> retained;
        std::unordered_map<RenderObjectId, const RenderObject*, RenderObjectIdHash> objects;
        if (preparation) {
            for (const RenderObject& object: preparation->World.GetObjects()) {
                objects.emplace(object.Id, &object);
            }
        }
        NInternal::ValidatePreparedExecution(
                graph,
                frame,
                target,
                [&](const DrawCommandData& draw, const NInternal::GraphAttachmentFormats& attachments)
                        -> const NGraphics::GraphicsPipelineDescriptor* {
                    ResolvedDraw selected;
                    if (preparation) {
                        const auto found = objects.find(draw.ObjectId);
                        if (found == objects.end()) {
                            Invalid("Draw does not refer to an object in the immutable RenderWorld");
                        }
                        const RenderObject& object = *found->second;
                        if (object.Mesh.GetResource() != draw.Mesh || object.Mesh.GetVersion() != draw.MeshVersion ||
                            object.Material.GetResource() != draw.Material ||
                            object.Material.GetVersion() != draw.MaterialVersion) {
                            Invalid("Draw versions do not match the immutable RenderWorld");
                        }
                        auto choice = std::ranges::find_if(choices, [&](const MaterialChoice& candidate) {
                            return candidate.Handle == draw.Material && candidate.Version == draw.MaterialVersion &&
                                   candidate.Attachments == attachments;
                        });
                        if (choice == choices.end()) {
                            choices.push_back({draw.Material,
                                               draw.MaterialVersion,
                                               attachments,
                                               PrepareAutomaticMaterial(object, attachments, *preparation)});
                            choice = std::prev(choices.end());
                        }
                        selected.Surface = choice->Selection.Surface;
                        if (!selected.Surface) {
                            preparation->Diagnostics.push_back(
                                    {draw.ObjectId, choice->Selection.Status, choice->Selection.Dependency});
                            return nullptr;
                        }
                        try {
                            selected.Geometry = PrepareMesh(object.Mesh, object.MeshIdentity);
                        } catch (const NCommon::Exception& error) {
                            if (error.code() != NCommon::EError::INVALID_ARGUMENT) {
                                throw;
                            }
                            preparation->Diagnostics.push_back({draw.ObjectId, EGraphPreparationStatus::UNSUPPORTED});
                            return nullptr;
                        }
                    } else {
                        selected = FindExplicitDraw(draw);
                    }
                    if (retained.insert(selected.Geometry.get()).second) {
                        uses.push_back(selected.Geometry);
                    }
                    if (retained.insert(selected.Surface.get()).second) {
                        uses.push_back(selected.Surface);
                    }
                    const auto& descriptor = selected.Surface->Key.GetDescriptor();
                    resolved.emplace(&draw, std::move(selected));
                    return &descriptor;
                },
                preparation&& static_cast<bool>(preparation->Pipelines.DescribeDepth));
        const auto chunks = RecordSecondaries(graph, frame, resolved);
        std::vector<std::pair<GraphResourceId, std::shared_ptr<TransientImage>>> transients;
        for (const GraphResourceLifetime& lifetime: graph.GetLifetimes()) {
            if (lifetime.Allocation) {
                auto transient = AcquireTransient(frame.FrameSlotIndex,
                                                  *lifetime.Allocation,
                                                  graph.GetResource(lifetime.Resource).ImageDescription);
                uses.push_back(transient);
                transients.emplace_back(lifetime.Resource, std::move(transient));
            }
        }
        const auto nativeImage = [&](GraphResourceId resource) {
            const auto found = std::ranges::find(transients, resource, [](const auto& entry) { return entry.first; });
            return found == transients.end() ? image : found->second->Allocation.GetImage();
        };
        const auto nativeView = [&](GraphResourceId resource) {
            const auto found = std::ranges::find(transients, resource, [](const auto& entry) { return entry.first; });
            return found == transients.end() ? view : found->second->View;
        };
        const VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                             .pNext = nullptr,
                                             .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                                             .pInheritanceInfo = nullptr};
        Check(vkBeginCommandBuffer(command, &begin));
        NVulkan::VulkanResourceStateTracker tracker;
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        tracker.ImportImage(image, range, NVulkan::MakeVulkanImageState(NVulkan::EVulkanResourceUsage::Undefined));
        for (const auto& entry: transients) {
            tracker.ImportImage(entry.second->Allocation.GetImage(),
                                {AttachmentAspect(entry.second->Description.Format), 0, 1, 0, 1},
                                NVulkan::MakeVulkanImageState(NVulkan::EVulkanResourceUsage::Undefined));
        }
        std::size_t transitionIndex = 0;
        const auto transitions = graph.GetTransitions();
        const auto applyTransitions = [&](std::size_t passIndex) {
            while (transitionIndex < transitions.size() && transitions[transitionIndex].PassIndex == passIndex) {
                const GraphTransition& transition = transitions[transitionIndex++];
                if (const auto barrier = tracker.TransitionImage(
                            {nativeImage(transition.Resource),
                             NInternal::VulkanUsage(transition.After,
                                                    transition.ReadsAttachment ||
                                                            transition.After == EResourceUsage::DEPTH_STENCIL_WRITE),
                             {AttachmentAspect(graph.GetResource(transition.Resource).ImageDescription.Format),
                              0,
                              1,
                              0,
                              1}})) {
                    NVulkan::RecordVulkanResourceBarrier(command, *barrier);
                }
            }
        };
        std::size_t chunkIndex = 0;
        for (std::size_t passIndex = 0; passIndex < graph.GetPasses().size(); ++passIndex) {
            const auto& pass = graph.GetPasses()[passIndex];
            applyTransitions(passIndex);
            const auto& color = pass.Description.ColorAttachments[0];
            const auto& extent = graph.GetResource(color.Resource).ImageDescription.Extent;
            const VkExtent2D renderExtent{extent.Width, extent.Height};
            VkRenderingAttachmentInfo attachment{};
            attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            attachment.imageView = nativeView(color.Resource);
            attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.loadOp = Load(color.Load);
            attachment.storeOp = Store(color.Store);
            std::copy(color.ClearColor.begin(), color.ClearColor.end(), attachment.clearValue.color.float32);
            VkRenderingAttachmentInfo depth{};
            if (pass.Description.DepthAttachment) {
                const GraphAttachment& description = *pass.Description.DepthAttachment;
                depth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                depth.imageView = nativeView(description.Resource);
                depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                depth.loadOp = Load(description.Load);
                depth.storeOp = Store(description.Store);
                depth.clearValue.depthStencil.depth = description.ClearDepth;
            }
            const bool parallelPass = chunkIndex < chunks.size() && chunks[chunkIndex].Range.PassIndex == passIndex &&
                                      chunks[chunkIndex].Secondary;
            const GraphRenderingScope rendering{command,
                                                renderExtent,
                                                attachment,
                                                pass.Description.DepthAttachment ? &depth : nullptr,
                                                parallelPass};
            if (parallelPass) {
                while (chunkIndex < chunks.size() && chunks[chunkIndex].Range.PassIndex == passIndex) {
                    VkCommandBuffer secondary = chunks[chunkIndex++].Command;
                    vkCmdExecuteCommands(command, 1, &secondary);
                }
            } else {
                RecordDraws(command, renderExtent, pass.Description.DrawCommands, resolved);
                while (chunkIndex < chunks.size() && chunks[chunkIndex].Range.PassIndex == passIndex) {
                    ++chunkIndex;
                }
            }
        }
        applyTransitions(graph.GetPasses().size());
        Check(vkEndCommandBuffer(command));
    }
};

GraphPresentation::GraphPresentation(NWindow::Window& window,
                                     const NGraphics::PresentationConfig& config,
                                     GraphRecordingConfig recording)
    : m_impl(std::make_unique<Impl>(window, config, recording))
    , m_owner(NGraphics::NBackend::CompletionAccess::NewOwner()) {
}
GraphPresentation::~GraphPresentation() = default;

std::shared_ptr<GraphPresentation::Impl::Mesh>
GraphPresentation::Impl::PrepareMesh(const NResources::ResourceLease<NResources::MeshData>& mesh,
                                     const NResources::ResourceIdentity& identity) {
    const auto revision = GetVersion(identity, mesh);
    const auto found = std::ranges::find_if(Meshes, [&](const auto& entry) {
        return entry->Revision.Handle == revision.Handle && entry->Revision.Version == revision.Version;
    });
    if (found != Meshes.end()) {
        (*found)->LastUse = NextFrame;
        return *found;
    }
    if (!mesh.IsValid() || mesh->GetVertices().empty() || mesh->GetIndices().empty() ||
        mesh->GetIndices().size() % 3 != 0 || mesh->GetIndices().size() > std::numeric_limits<std::uint32_t>::max()) {
        Invalid("Invalid prepared indexed triangle mesh");
    }
    for (const NResources::MeshVertex& vertex: mesh->GetVertices()) {
        for (float value: vertex.Position) {
            if (!std::isfinite(value)) {
                Invalid("Nonfinite mesh position");
            }
        }
    }
    for (std::uint32_t index: mesh->GetIndices()) {
        if (index >= mesh->GetVertices().size()) {
            Invalid("Mesh index exceeds vertex count");
        }
    }
    const auto allocate = [&](const auto& data, NGraphics::EBufferUsage usage) {
        const std::span<const std::byte> bytes = std::as_bytes(std::span{data});
        NVulkan::VulkanBufferAllocation buffer = NVulkan::CreateVulkanBuffer(
                Memory,
                {.SizeBytes = bytes.size(),
                 .Usage = NGraphics::BufferUsage(usage),
                 .Access = NGraphics::EBufferAccess::CpuWrite | NGraphics::EBufferAccess::GpuRead});
        std::memcpy(buffer.Map(), bytes.data(), bytes.size());
        buffer.Flush(0, bytes.size());
        buffer.Unmap();
        return buffer;
    };
    auto entry = std::make_shared<Mesh>(Mesh{
            .Revision = revision,
            .Payload = mesh.GetUseRecord(),
            .SourceGpu = mesh.GetGpuRepresentation(),
            .IndexCount = static_cast<std::uint32_t>(mesh->GetIndices().size()),
            .Vertices = allocate(mesh->GetVertices(), NGraphics::EBufferUsage::Vertex),
            .Indices = allocate(mesh->GetIndices(), NGraphics::EBufferUsage::Index),
            .LastUse = NextFrame,
    });
    Meshes.push_back(entry);
    if (identity.IsValid()) {
        std::erase_if(Meshes, [&](const auto& old) {
            return old != entry && !old->Explicit && old->Revision.Handle == revision.Handle;
        });
    }
    return entry;
}

void GraphPresentation::PrepareMesh(NResources::ResourceLease<NResources::MeshData> mesh) {
    m_impl->CheckThread();
    m_impl->PrepareMesh(mesh, {})->Explicit = true;
}

void GraphPresentation::PrepareMaterial(NResources::ResourceLease<NGraphics::Material> material,
                                        NGraphics::GraphicsPipelineDescriptor pipeline) {
    m_impl->CheckThread();
    if (!material.IsValid() || !SupportsMaterial(pipeline) ||
        pipeline.DepthAttachmentFormat != NGraphics::EPixelFormat::UNDEFINED) {
        Invalid("Unsupported material/pipeline layout");
    }
    const std::vector layout(material->GetLayout().begin(), material->GetLayout().end());
    if (!pipeline.MaterialBindings.empty() && pipeline.MaterialBindings != layout) {
        Invalid("Pipeline bindings differ from the material layout");
    }
    pipeline.MaterialBindings = layout;
    NGraphics::PipelineKey key{std::move(pipeline)};
    const auto revision = GetVersion({}, material);
    for (const auto& entry: m_impl->Materials) {
        if (!entry->Dependencies && entry->Revision == revision) {
            if (entry->Key != key) {
                Invalid("Material version already prepared with another pipeline");
            }
            return;
        }
    }
    auto entry = std::make_shared<Impl::Material>(Impl::Material{
            .Revision = revision,
            .Payload = material.GetUseRecord(),
            .SourceGpu = material.GetGpuRepresentation(),
            .Key = std::move(key),
    });
    const auto find = [](const auto& entries, const NResources::ResourceIdentity& identity) -> const auto& {
        const auto found = std::find_if(entries.rbegin(), entries.rend(), [&](const auto& asset) {
            return asset->Explicit && asset->Revision.Identity == identity;
        });
        if (found == entries.rend()) {
            Invalid("Material dependency was not explicitly prepared");
        }
        return *found;
    };
    const auto explicitBindingWrites = Impl::ResolveBindings(
            *material,
            [&](std::uint32_t, const auto& identity) -> const auto& { return find(m_impl->Images, identity); },
            [&](std::uint32_t, const auto& identity) -> const auto& { return find(m_impl->Samplers, identity); },
            entry->BindingOwners);
    entry->Pipeline = &m_impl->Pipelines->Prepare(entry->Key);
    if (!layout.empty()) {
        entry->Descriptor = m_impl->Descriptors->Acquire({layout, explicitBindingWrites});
    }
    m_impl->Materials.push_back(std::move(entry));
}

std::shared_ptr<GraphPresentation::Impl::Image>
GraphPresentation::Impl::PrepareImage(const NResources::ResourceIdentity& identity,
                                      NResources::ResourceLease<NResources::ImageData> lease,
                                      bool explicitPreparation) {
    const auto revision = GetVersion(identity, lease);
    const auto found =
            std::ranges::find(Images, revision, [](const auto& entry) -> const auto& { return entry->Revision; });
    std::shared_ptr<Image> image;
    if (found != Images.end()) {
        image = *found;
    } else {
        const std::uint32_t width = lease->GetWidth();
        const std::uint32_t height = lease->GetHeight();
        if (width == 0 || height == 0 || lease->GetFormat() != NResources::EImagePixelFormat::RGBA8 ||
            static_cast<std::uint64_t>(width) * height > std::numeric_limits<std::size_t>::max() / 4 ||
            lease->GetPixels().size() != static_cast<std::size_t>(width) * height * 4) {
            Invalid("Invalid prepared RGBA8 image");
        }
        image = std::make_shared<Image>();
        image->Device = Device.GetHandle();
        image->Revision = revision;
        image->Lease = std::move(lease);
        image->Allocation = NVulkan::CreateVulkanImage(
                Memory,
                {.Extent = {width, height, 1},
                 .Format = NGraphics::EImageFormat::RGBA8_UNORM,
                 .Usage = NGraphics::EImageUsage::TransferDestination | NGraphics::EImageUsage::Sampled,
                 .Access = NGraphics::ImageAccess(NGraphics::EImageAccess::GpuRead)});
        NGraphics::ImageViewDescriptor view{};
        view.Aspects = NGraphics::ImageAspect(NGraphics::EImageAspect::Color);
        image->View = Device.CreateImageView(image->Allocation.GetImage(), view);
        Images.reserve(Images.size() + 1);
        image->Upload = Uploads.UploadImage(image->Allocation, std::as_bytes(std::span{image->Lease->GetPixels()}));
        Images.push_back(image);
        std::erase_if(Images, [&](const auto& old) {
            return old != image && !old->Explicit && old->Revision.Handle == revision.Handle;
        });
    }
    image->LastUse = NextFrame;
    if (explicitPreparation && !image->Explicit) {
        UploadSubmissions.Wait(image->Upload, std::numeric_limits<std::uint64_t>::max());
        Uploads.ReleaseCompleted();
        image->Explicit = true;
        // The explicit path chooses the most recently explicitly prepared binding.
        const auto position = std::ranges::find(Images, image);
        std::rotate(position, std::next(position), Images.end());
    }
    return image;
}

void GraphPresentation::PrepareImage(NResources::ResourceManager& resources,
                                     NResources::ResourceHandle<NResources::ImageData> handle) {
    m_impl->CheckThread();
    auto observed = resources.Observe(handle);
    if (!observed.Lease || observed.Status.Identity->GetResourceClass() != "image") {
        Invalid("Image is not ready or has the wrong resource class");
    }
    (void)m_impl->PrepareImage(*observed.Status.Identity, std::move(*observed.Lease), true);
}

std::shared_ptr<GraphPresentation::Impl::Sampler>
GraphPresentation::Impl::PrepareSampler(const NResources::ResourceIdentity& identity,
                                        NResources::ResourceLease<NGraphics::SamplerDescriptor> lease,
                                        bool explicitPreparation) {
    const auto revision = GetVersion(identity, lease);
    const auto found =
            std::ranges::find(Samplers, revision, [](const auto& entry) -> const auto& { return entry->Revision; });
    std::shared_ptr<Sampler> sampler;
    if (found != Samplers.end()) {
        sampler = *found;
    } else {
        const NGraphics::SamplerDescriptor& desc = *lease;
        if (!std::isfinite(desc.MinLod) || !std::isfinite(desc.MaxLod) || desc.MinLod < 0 ||
            desc.MaxLod < desc.MinLod) {
            Invalid("Invalid sampler LOD range");
        }
        sampler = std::make_shared<Sampler>();
        sampler->Device = Device.GetHandle();
        sampler->Revision = revision;
        sampler->Lease = std::move(lease);
        sampler->Handle = Device.CreateSampler(desc);
        Samplers.push_back(sampler);
        std::erase_if(Samplers, [&](const auto& old) {
            return old != sampler && !old->Explicit && old->Revision.Handle == revision.Handle;
        });
    }
    sampler->LastUse = NextFrame;
    if (explicitPreparation && !sampler->Explicit) {
        sampler->Explicit = true;
        const auto position = std::ranges::find(Samplers, sampler);
        std::rotate(position, std::next(position), Samplers.end());
    }
    return sampler;
}

void GraphPresentation::PrepareSampler(NResources::ResourceManager& resources,
                                       NResources::ResourceHandle<NGraphics::SamplerDescriptor> handle) {
    m_impl->CheckThread();
    auto observed = resources.Observe(handle);
    if (!observed.Lease || observed.Status.Identity->GetResourceClass() != "sampler") {
        Invalid("Sampler is not ready or has the wrong resource class");
    }
    (void)m_impl->PrepareSampler(*observed.Status.Identity, std::move(*observed.Lease), true);
}

namespace {

template<typename T>
std::optional<NResources::ResourceStatus> CaptureBinding(NResources::ResourceManager& resources,
                                                         const NGraphics::MaterialBinding& binding,
                                                         NResources::ResourceLease<T>& lease,
                                                         std::optional<ResourceVersion<T>>& destination) {
    const NResources::ResourceIdentity* identity = BindingIdentity<T>(binding);
    if (identity == nullptr) {
        return std::nullopt;
    }
    NResources::ResourceHandle<T> handle;
    try {
        handle = resources.Request<T>(*identity);
    } catch (const NCommon::Exception& error) {
        if (error.code() != NCommon::EError::INVALID_ARGUMENT) {
            throw;
        }
        return NResources::ResourceStatus{.Reference = NResources::EResourceReferenceStatus::TYPE_MISMATCH,
                                          .Identity = *identity,
                                          .State = {},
                                          .Failure = {}};
    }
    auto observed = resources.Observe(handle);
    if (!observed.Lease) {
        if (!observed.Status.Identity) {
            observed.Status.Identity = *identity;
        }
        return std::move(observed.Status);
    }
    destination = GetVersion(*identity, *observed.Lease);
    lease = std::move(*observed.Lease);
    return std::nullopt;
}

} // namespace

std::expected<GraphPresentation::Impl::MaterialSnapshot, GraphPresentation::Impl::MaterialSelection>
GraphPresentation::Impl::CaptureDependencies(const NResources::ResourceIdentity& pipelineIdentity,
                                             const NGraphics::Material& material,
                                             Preparation& preparation) {
    using EStatus = EGraphPreparationStatus;
    auto& resources = preparation.Resources;
    // Capture each dependency as a typed revision plus the exact lease used to build the bundle.
    const auto handles = preparation.Pipelines.ResolveShaders(pipelineIdentity);
    if (!handles) {
        return std::unexpected(MaterialSelection{.Status = EStatus::PIPELINE_UNAVAILABLE});
    }

    MaterialSnapshot snapshot;
    for (const auto handle: *handles) {
        auto observed = resources.Observe(handle);
        if (!observed.Lease) {
            return std::unexpected(MaterialSelection{.Status = EStatus::DEPENDENCY_UNAVAILABLE,
                                                     .Dependency = std::move(observed.Status)});
        }
        snapshot.Versions.Shaders.push_back(
                {(*observed.Lease)->GetStage(), GetVersion(*observed.Status.Identity, *observed.Lease)});
        snapshot.Shaders.push_back({std::move(*observed.Status.Identity), std::move(*observed.Lease)});
    }
    std::ranges::sort(snapshot.Versions.Shaders, {}, &ShaderVersion::Stage);

    for (const NGraphics::MaterialBinding& binding: material.GetBindings()) {
        if (binding.Type == NGraphics::EMaterialBindingType::UniformBuffer ||
            binding.Type == NGraphics::EMaterialBindingType::StorageBuffer) {
            return std::unexpected(MaterialSelection{.Status = EStatus::UNSUPPORTED});
        }
        BindingSnapshot& captured = snapshot.Bindings.emplace_back(BindingSnapshot{.Binding = &binding});
        BindingVersion version{.Binding = binding.Binding, .Image = {}, .Sampler = {}};
        if (auto missing = CaptureBinding(resources, binding, captured.Image, version.Image)) {
            return std::unexpected(
                    MaterialSelection{.Status = EStatus::DEPENDENCY_UNAVAILABLE, .Dependency = std::move(*missing)});
        }
        if (auto missing = CaptureBinding(resources, binding, captured.Sampler, version.Sampler)) {
            return std::unexpected(
                    MaterialSelection{.Status = EStatus::DEPENDENCY_UNAVAILABLE, .Dependency = std::move(*missing)});
        }
        snapshot.Versions.Bindings.push_back(std::move(version));
    }
    std::ranges::sort(snapshot.Versions.Bindings, {}, &BindingVersion::Binding);
    return snapshot;
}

bool GraphPresentation::Impl::DependenciesAreCurrent(const NResources::ResourceManager& resources,
                                                     const DependencyVersions& versions) {
    return std::ranges::all_of(versions.Shaders,
                               [&](const ShaderVersion& shader) { return IsCurrent(resources, shader.Revision); }) &&
           std::ranges::all_of(versions.Bindings, [&](const BindingVersion& binding) {
               return (!binding.Image || IsCurrent(resources, *binding.Image)) &&
                      (!binding.Sampler || IsCurrent(resources, *binding.Sampler));
           });
}

std::expected<NGraphics::GraphicsPipelineDescriptor, GraphPresentation::Impl::MaterialSelection>
GraphPresentation::Impl::DescribePipeline(const NGraphics::Material& material,
                                          const NInternal::GraphAttachmentFormats& attachments,
                                          const Preparation& preparation,
                                          const MaterialSnapshot& snapshot) {
    using EStatus = EGraphPreparationStatus;
    const NResources::ResourceManager& resources = preparation.Resources;
    // The provider may observe a replacement while constructing Shader objects.
    // Both the exact artifact pointers and the versions must match our capture.
    std::optional<NGraphics::GraphicsPipelineDescriptor> pipeline;
    try {
        if (attachments.Depth == NGraphics::EPixelFormat::UNDEFINED && preparation.Pipelines.Describe) {
            pipeline = preparation.Pipelines.Describe(material.GetPipeline(),
                                                      attachments.Color,
                                                      attachments.Samples,
                                                      snapshot.Shaders);
        } else if (attachments.Depth != NGraphics::EPixelFormat::UNDEFINED && preparation.Pipelines.DescribeDepth) {
            pipeline = preparation.Pipelines.DescribeDepth(material.GetPipeline(),
                                                           attachments.Color,
                                                           attachments.Depth,
                                                           attachments.Samples,
                                                           snapshot.Shaders);
        }
    } catch (const NCommon::Exception&) {
        if (!DependenciesAreCurrent(resources, snapshot.Versions)) {
            return std::unexpected(MaterialSelection{.Status = EStatus::DEPENDENCY_CHANGED});
        }
        throw;
    }
    if (!DependenciesAreCurrent(resources, snapshot.Versions)) {
        return std::unexpected(MaterialSelection{.Status = EStatus::DEPENDENCY_CHANGED});
    }
    if (!pipeline) {
        return std::unexpected(MaterialSelection{.Status = EStatus::PIPELINE_UNAVAILABLE});
    }
    const auto sameShader = [](const NGraphics::Shader& shader, const GraphShaderSnapshot& shaderSnapshot) {
        return shader.GetArtifactResource() == shaderSnapshot.Lease.GetResource() &&
               shader.GetArtifactIdentity() == shaderSnapshot.Identity &&
               shader.GetArtifact().get() == shaderSnapshot.Lease.Get();
    };
    const bool hasExactShaders =
            pipeline->Shaders.size() == snapshot.Shaders.size() &&
            std::ranges::all_of(snapshot.Shaders, [&](const GraphShaderSnapshot& shaderSnapshot) {
                return std::ranges::count_if(pipeline->Shaders, [&](const NGraphics::Shader& shader) {
                           return sameShader(shader, shaderSnapshot);
                       }) == 1;
            });
    if (!hasExactShaders) {
        return std::unexpected(MaterialSelection{.Status = EStatus::DEPENDENCY_CHANGED});
    }

    const std::vector layout(material.GetLayout().begin(), material.GetLayout().end());
    if (!SupportsMaterial(*pipeline) || !NInternal::MatchesAttachments(*pipeline, attachments) ||
        ((preparation.StandardLayout || !pipeline->MaterialBindings.empty()) && pipeline->MaterialBindings != layout)) {
        return std::unexpected(MaterialSelection{.Status = EStatus::UNSUPPORTED});
    }
    pipeline->MaterialBindings = layout;
    return std::move(*pipeline);
}

std::shared_ptr<GraphPresentation::Impl::Material>
GraphPresentation::Impl::PrepareMaterialBundle(const RenderObject& object,
                                               const ResourceVersion<NGraphics::Material>& revision,
                                               NGraphics::PipelineKey key,
                                               MaterialSnapshot& snapshot) {
    // Individual uploads can outlive this attempt. Only an entirely ready bundle
    // gets a descriptor set or becomes visible to a draw.
    std::vector<std::pair<std::uint32_t, std::shared_ptr<Image>>> images;
    std::vector<std::pair<std::uint32_t, std::shared_ptr<Sampler>>> samplers;
    bool isUploadPending = false;
    for (BindingSnapshot& binding: snapshot.Bindings) {
        if (binding.Image.IsValid()) {
            const auto& identity = *BindingIdentity<NResources::ImageData>(*binding.Binding);
            auto image = PrepareImage(identity, std::move(binding.Image), false);
            if (!UploadSubmissions.IsCompleted(image->Upload)) {
                isUploadPending = true;
            }
            images.emplace_back(binding.Binding->Binding, std::move(image));
        }
        if (binding.Sampler.IsValid()) {
            const auto& identity = *BindingIdentity<NGraphics::SamplerDescriptor>(*binding.Binding);
            samplers.emplace_back(binding.Binding->Binding,
                                  PrepareSampler(identity, std::move(binding.Sampler), false));
        }
    }
    if (isUploadPending) {
        return {};
    }

    auto entry = std::make_shared<Material>(Material{
            .Revision = revision,
            .Payload = object.Material.GetUseRecord(),
            .SourceGpu = object.Material.GetGpuRepresentation(),
            .Key = std::move(key),
            .Shaders = std::move(snapshot.Shaders),
            .LastUse = NextFrame,
    });
    const auto automaticBindingWrites = ResolveBindings(
            *object.Material,
            [&](std::uint32_t binding, const auto&) -> const auto& {
                return std::ranges::find(images, binding, &decltype(images)::value_type::first)->second;
            },
            [&](std::uint32_t binding, const auto&) -> const auto& {
                return std::ranges::find(samplers, binding, &decltype(samplers)::value_type::first)->second;
            },
            entry->BindingOwners);
    const auto reusable =
            std::ranges::find_if(Materials, [&](const auto& previous) { return previous->Key == entry->Key; });
    if (reusable != Materials.end()) {
        entry->PipelineOwner = (*reusable)->PipelineOwner;
        entry->Pipeline = (*reusable)->Pipeline;
    } else {
        entry->PipelineOwner =
                std::make_shared<NVulkan::VulkanGraphicsPipeline>(Device, Physical, entry->Key.GetDescriptor());
        entry->Pipeline = entry->PipelineOwner.get();
    }
    const auto layout = object.Material->GetLayout();
    if (!layout.empty()) {
        entry->DescriptorOwner =
                NInternal::GraphDescriptorAccess::Allocate(*Descriptors, {layout, automaticBindingWrites});
        entry->Descriptor = *entry->DescriptorOwner;
    }
    return entry;
}

void GraphPresentation::Impl::PublishMaterial(const std::shared_ptr<Material>& entry, DependencyVersions versions) {
    // The cache drops superseded ownership. Accepted submissions keep their own
    // exact bundle alive until the graphics timeline retires their use records.
    entry->Dependencies = std::move(versions);
    Materials.push_back(entry);
    std::erase_if(Materials, [&](const auto& old) {
        return old->Dependencies && old->Revision.Handle == entry->Revision.Handle &&
               (old->Revision != entry->Revision || old->Dependencies != entry->Dependencies);
    });
}

GraphPresentation::Impl::MaterialSelection
GraphPresentation::Impl::PrepareAutomaticMaterial(const RenderObject& object,
                                                  const NInternal::GraphAttachmentFormats& attachments,
                                                  Preparation& preparation) {
    using EStatus = EGraphPreparationStatus;
    auto snapshot = CaptureDependencies(object.Material->GetPipeline(), *object.Material, preparation);
    if (!snapshot) {
        return std::move(snapshot.error());
    }
    auto pipeline = DescribePipeline(*object.Material, attachments, preparation, *snapshot);
    if (!pipeline) {
        return std::move(pipeline.error());
    }
    const auto revision = GetVersion(object.MaterialIdentity, object.Material);
    try {
        NGraphics::PipelineKey key{std::move(*pipeline)};
        const auto found = std::ranges::find_if(Materials, [&](const auto& entry) {
            return entry->Dependencies == snapshot->Versions && entry->Revision == revision && entry->Key == key;
        });
        if (found != Materials.end()) {
            (*found)->LastUse = NextFrame;
            return {.Surface = *found};
        }
        auto entry = PrepareMaterialBundle(object, revision, std::move(key), *snapshot);
        if (!entry) {
            return {.Status = EStatus::UPLOAD_PENDING};
        }
        if (!DependenciesAreCurrent(preparation.Resources, snapshot->Versions)) {
            return {.Status = EStatus::DEPENDENCY_CHANGED};
        }
        PublishMaterial(entry, std::move(snapshot->Versions));
        return {.Surface = std::move(entry)};
    } catch (const NCommon::Exception& error) {
        if (error.code() == NCommon::EError::NOT_READY) {
            return {.Status = EStatus::UPLOAD_PENDING};
        }
        if (error.code() == NCommon::EError::INVALID_ARGUMENT || error.code() == NCommon::EError::UNSUPPORTED) {
            return {.Status = EStatus::UNSUPPORTED};
        }
        throw;
    }
}

void GraphPresentation::Impl::CollectUnusedAssets() {
    // Keep warm variants across scene switches and transient WSI interruptions.
    // Cache removal only drops its own reference; the submission manager owns in-use entries.
    constexpr std::uint64_t idleFrames = 120;
    const auto expired = [this](const auto& entry) { return NextFrame - entry->LastUse > idleFrames; };
    std::erase_if(Materials, [&](const auto& entry) { return entry->Dependencies && expired(entry); });
    const auto unused = [&](const auto& entry) { return !entry->Explicit && expired(entry); };
    std::erase_if(Meshes, unused);
    std::erase_if(Images, unused);
    std::erase_if(Samplers, unused);
}

NGraphics::EPixelFormat GraphPresentation::GetColorFormat() const {
    m_impl->CheckThread();
    return ColorFormat(m_impl->Swapchain.GetPlan().SurfaceFormat.format);
}
void GraphPresentation::SetPresentationSize(int width, int height) {
    m_impl->CheckThread();
    m_impl->Path.SetFramebufferSize({width, height});
}
NGraphics::FrameSubmissionResult GraphPresentation::Render(RenderFrameIdentity frame, const BuildGraph& build) {
    return Render(frame, build, nullptr);
}

GraphRenderResult GraphPresentation::Render(const RenderWorld& world,
                                            NResources::ResourceManager& resources,
                                            const GraphPipelineProvider& pipelines,
                                            const BuildGraph& build) {
    if (!pipelines.ResolveShaders || !pipelines.Describe) {
        Invalid("Automatic graph preparation requires a pipeline provider");
    }
    GraphRenderResult result;
    Preparation preparation{world, resources, pipelines, result.Diagnostics};
    result.Submission = Render(world.GetFrame(), build, &preparation);
    return result;
}

GraphRenderResult GraphPresentation::Render(const RenderWorld& world,
                                            const RenderPlan& plan,
                                            const ViewSelection& view,
                                            NResources::ResourceManager& resources,
                                            const StandardGraphOptions& options) {
    m_impl->CheckThread();
    if (world.GetFrame() != plan.GetFrame() || world.GetFrame() != view.GetFrame()) {
        Invalid("Standard 3D world, plan and view must identify the same frame");
    }

    GraphRenderResult result;
    const GraphPipelineProvider pipelines = NInternal::MakeStandardPipelineProvider(resources);
    Preparation preparation{world, resources, pipelines, result.Diagnostics, true};
    result.Submission = Render(
            world.GetFrame(),
            [&](const std::shared_ptr<const SwapchainGraphTarget>& target) {
                const bool hasCamera =
                        view.GetCamera() && std::ranges::any_of(world.GetViews(), [&](const RenderView& candidate) {
                            return candidate.Id == view.GetCamera()->Id;
                        });
                const ViewSelection& selection = hasCamera ? view : ViewSelection{world.GetFrame(), 0, 0, std::nullopt};
                StandardViewGraph graph = BuildStandardViewGraph(plan, selection, target, options);
                if (!graph.HasCamera) {
                    result.Diagnostics.push_back({view.GetCamera() ? view.GetCamera()->Id : RenderObjectId{},
                                                  EGraphPreparationStatus::CAMERA_UNAVAILABLE});
                }
                return std::move(graph.Graph);
            },
            &preparation);
    return result;
}

NGraphics::FrameSubmissionResult
GraphPresentation::Render(RenderFrameIdentity frame, const BuildGraph& build, Preparation* preparation) {
    m_impl->CheckThread();
    if (!build || frame.ApplicationFrameIndex != m_impl->NextFrame ||
        frame.FrameSlotIndex != frame.ApplicationFrameIndex % m_impl->MaxFrames) {
        Invalid("Invalid graph frame identity or producer");
    }
    NGraphics::FrameSubmissionResult result;
    NGraphics::NBackend::SubmissionUseSet resourceUses;
    try {
        (void)m_impl->Path.PollCompletedFrames();
        if (preparation) {
            m_impl->Uploads.ReleaseCompleted();
            m_impl->CollectUnusedAssets();
        }
        const auto submitted = m_impl->Path.Render(
                frame.ApplicationFrameIndex,
                {},
                [&](NVulkan::VulkanQueueCompletion completion) noexcept {
                    result.Completion = NGraphics::NBackend::CompletionAccess::Make(m_owner, completion.Value);
                    ++m_impl->NextFrame;
                },
                [&](VkCommandBuffer command,
                    VkImage image,
                    VkImageView view,
                    const NVulkan::VulkanSwapchainPlan& plan) {
                    m_impl->Record(command, image, view, plan, frame, build, preparation, resourceUses);
                },
                resourceUses);
        switch (submitted.Status) {
        case NVulkan::EVulkanClearPresentStatus::PRESENTED:
            result.Status = NGraphics::EFrameSubmissionStatus::PRESENTED;
            break;
        case NVulkan::EVulkanClearPresentStatus::NOT_READY:
            result.Status = NGraphics::EFrameSubmissionStatus::NOT_READY;
            break;
        case NVulkan::EVulkanClearPresentStatus::OUT_OF_DATE:
            result.Status = NGraphics::EFrameSubmissionStatus::OUT_OF_DATE;
            break;
        case NVulkan::EVulkanClearPresentStatus::SUSPENDED:
            result.Status = NGraphics::EFrameSubmissionStatus::SUSPENDED;
            break;
        }
    } catch (...) {
        result.Status = NGraphics::EFrameSubmissionStatus::FAILED;
        result.Failure = std::current_exception();
    }
    return result;
}
bool GraphPresentation::IsCompleted(NGraphics::CompletionPoint completion) const {
    m_impl->CheckThread();
    if (!completion.IsValid() || !NGraphics::NBackend::CompletionAccess::Owns(completion, m_owner))
        Invalid("Foreign graph completion");
    return m_impl->Path.IsCompleted({.Value = completion.GetValue()});
}
NGraphics::FrameSubmissionSetResult GraphPresentation::RenderWithCompletion(RenderFrameIdentity frame,
                                                                            const BuildGraph& build) {
    const NGraphics::FrameSubmissionResult result = Render(frame, build);
    return {
            .Status = result.Status,
            .Completion = NGraphics::CompletionSet{result.Completion},
            .Failure = result.Failure,
    };
}

NGraphics::ECompletionStatus GraphPresentation::GetCompletionStatus(const NGraphics::CompletionSet& completion) const {
    m_impl->CheckThread();
    return NGraphics::NBackend::CompletionAccess::GetStatus(
            completion,
            m_owner,
            [this](NGraphics::CompletionPoint point) {
                NGraphics::NBackend::CompletionAccess::ValidateDefaultQueue(point);
                return m_impl->Path.GetCompletionStatus({.Value = point.GetValue()});
            });
}

NGraphics::ESubmissionDrainStatus GraphPresentation::DrainSubmissions(const NGraphics::CompletionSet& completion) {
    m_impl->CheckThread();
    NGraphics::NBackend::CompletionAccess::ValidateOwner(completion, m_owner);
    for (const NGraphics::CompletionPoint point: completion.GetPoints()) {
        NGraphics::NBackend::CompletionAccess::ValidateDefaultQueue(point);
    }
    return m_impl->Path.DrainSubmissions();
}
} // namespace NRenderer

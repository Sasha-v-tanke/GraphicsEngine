#include "compute_execution_shaders.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <graphics/vulkan/command/compute_scope.h>
#include <graphics/vulkan/command/rendering_scope.h>
#include <graphics/vulkan/frame_context.h>
#include <graphics/vulkan/submission_manager.h>
#include <gtest/gtest.h>
#include <lib/common/error/exception.h>

namespace {

// GLSL used for the embedded SPIR-V fixture:
// compute.comp: layout(local_size_x=1) in; layout(set=0,binding=0) buffer B { vec4 value; } b;
//               void main() { b.value=vec4(0.25,0.5,0.75,1.0); }
// screen.vert:  a full-screen triangle generated from gl_VertexIndex.
// color.frag:   layout(set=0,binding=0) readonly buffer B { vec4 value; } b;
//               layout(location=0) out vec4 color; void main() { color=b.value; }
// No runtime compiler or public ComputePipelineDescriptor is involved.
struct ComputeExecutionFixture {
    VkDevice Device = VK_NULL_HANDLE;
    VkSemaphore Gate = VK_NULL_HANDLE;
    VkBuffer Storage = VK_NULL_HANDLE;
    VkDeviceMemory StorageMemory = VK_NULL_HANDLE;
    VkBuffer Readback = VK_NULL_HANDLE;
    VkDeviceMemory ReadbackMemory = VK_NULL_HANDLE;
    VkImage Color = VK_NULL_HANDLE;
    VkDeviceMemory ColorMemory = VK_NULL_HANDLE;
    VkImageView ColorView = VK_NULL_HANDLE;
    VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
    VkDescriptorPool DescriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout PipelineLayout = VK_NULL_HANDLE;
    VkPipeline ComputePipeline = VK_NULL_HANDLE;
    VkPipeline GraphicsPipeline = VK_NULL_HANDLE;
    VkShaderModule ComputeShader = VK_NULL_HANDLE;
    VkShaderModule VertexShader = VK_NULL_HANDLE;
    VkShaderModule FragmentShader = VK_NULL_HANDLE;

    ~ComputeExecutionFixture() {
        if (Device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(Device);
            vkDestroyPipeline(Device, GraphicsPipeline, nullptr);
            vkDestroyPipeline(Device, ComputePipeline, nullptr);
            vkDestroyShaderModule(Device, FragmentShader, nullptr);
            vkDestroyShaderModule(Device, VertexShader, nullptr);
            vkDestroyShaderModule(Device, ComputeShader, nullptr);
            vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
            vkDestroyDescriptorPool(Device, DescriptorPool, nullptr);
            vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
            vkDestroyImageView(Device, ColorView, nullptr);
            vkDestroyImage(Device, Color, nullptr);
            vkFreeMemory(Device, ColorMemory, nullptr);
            vkDestroyBuffer(Device, Readback, nullptr);
            vkFreeMemory(Device, ReadbackMemory, nullptr);
            vkDestroyBuffer(Device, Storage, nullptr);
            vkFreeMemory(Device, StorageMemory, nullptr);
            vkDestroySemaphore(Device, Gate, nullptr);
        }
    }
};

class FixtureDescriptorOwner final: public NVulkan::VulkanComputeRepresentationOwner {
public:
    FixtureDescriptorOwner(NVulkan::VulkanComputeDomain domain,
                           std::shared_ptr<ComputeExecutionFixture> fixture,
                           VkDescriptorSet set)
        : VulkanComputeRepresentationOwner(domain)
        , m_fixture(std::move(fixture))
        , m_set(set)
        , m_buffer{m_fixture->Storage, 0, 16} {
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = m_set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &m_buffer;
        vkUpdateDescriptorSets(m_fixture->Device, 1, &write, 0, nullptr);
    }

    [[nodiscard]] NVulkan::VulkanComputeDescriptorSetBinding Resolve() const {
        const std::array buffers{IssueBuffer(0,
                                             m_buffer.buffer,
                                             m_buffer.offset,
                                             m_buffer.range,
                                             NVulkan::EVulkanResourceUsage::COMPUTE_STORAGE_WRITE)};
        return IssueSet(m_set, m_fixture->SetLayout, buffers, {});
    }

private:
    const std::shared_ptr<ComputeExecutionFixture> m_fixture;
    const VkDescriptorSet m_set;
    const VkDescriptorBufferInfo m_buffer;
};

class FixturePipelineOwner final: public NVulkan::VulkanComputeRepresentationOwner {
public:
    FixturePipelineOwner(NVulkan::VulkanComputeDomain domain, std::shared_ptr<ComputeExecutionFixture> fixture)
        : VulkanComputeRepresentationOwner(domain)
        , m_fixture(std::move(fixture))
        , m_pipeline(std::exchange(m_fixture->ComputePipeline, VK_NULL_HANDLE)) {
    }

    ~FixturePipelineOwner() override {
        vkDestroyPipeline(m_fixture->Device, m_pipeline, nullptr);
    }

    [[nodiscard]] NVulkan::VulkanResolvedComputePipeline Resolve() const {
        const std::array layouts{
                NVulkan::VulkanComputeSetLayout{m_fixture->SetLayout,
                                                {{0, false, NVulkan::EVulkanResourceUsage::COMPUTE_STORAGE_WRITE}}}};
        return IssuePipeline(m_pipeline, m_fixture->PipelineLayout, layouts);
    }

private:
    const std::shared_ptr<ComputeExecutionFixture> m_fixture;
    const VkPipeline m_pipeline;
};

struct InstanceOwner {
    std::atomic<int> ValidationErrors = 0;
    VkInstance Instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT Messenger = VK_NULL_HANDLE;

    ~InstanceOwner() {
        if (Messenger != VK_NULL_HANDLE) {
            vkDestroyDebugUtilsMessengerEXT(Instance, Messenger, nullptr);
        }
        if (Instance != VK_NULL_HANDLE) {
            vkDestroyInstance(Instance, nullptr);
        }
    }
};

VKAPI_ATTR VkBool32 VKAPI_CALL CountValidationErrors(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                     VkDebugUtilsMessageTypeFlagsEXT,
                                                     const VkDebugUtilsMessengerCallbackDataEXT*,
                                                     void* userData) {
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
        ++*static_cast<std::atomic<int>*>(userData);
    }
    return VK_FALSE;
}

std::uint32_t FindMemoryType(VkPhysicalDevice physicalDevice, std::uint32_t allowed, VkMemoryPropertyFlags required) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &properties);
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((allowed & (1U << index)) != 0 && (properties.memoryTypes[index].propertyFlags & required) == required) {
            return index;
        }
    }
    return UINT32_MAX;
}

VkShaderModule MakeShaderModule(VkDevice device, const std::uint32_t* words, std::size_t count) {
    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = count * sizeof(std::uint32_t);
    info.pCode = words;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return module;
}

TEST(VulkanComputeExecution, ComputeWritesAndGraphicsReadsVerifiedPixel) {
    const bool requireVulkan = std::getenv("GRAPHICS_ENGINE_REQUIRE_COMPUTE_VULKAN") != nullptr;
    if (volkInitialize() != VK_SUCCESS) {
        ASSERT_FALSE(requireVulkan) << "Vulkan loader is required";
        GTEST_SKIP() << "Vulkan loader unavailable";
    }
    InstanceOwner instance;
    std::unique_ptr<NVulkan::VulkanDevice> device;
    auto fixtureOwner = std::make_shared<ComputeExecutionFixture>();
    auto& fixture = *fixtureOwner;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "ComputeExecutionTest";
    app.apiVersion = VK_API_VERSION_1_3;
    std::uint32_t layerCount = 0;
    ASSERT_EQ(vkEnumerateInstanceLayerProperties(&layerCount, nullptr), VK_SUCCESS);
    std::vector<VkLayerProperties> layers(layerCount);
    ASSERT_EQ(vkEnumerateInstanceLayerProperties(&layerCount, layers.data()), VK_SUCCESS);
    bool validationAvailable = false;
    for (const auto& layer: layers) {
        validationAvailable |= std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0;
    }
    std::uint32_t extensionCount = 0;
    ASSERT_EQ(vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr), VK_SUCCESS);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    ASSERT_EQ(vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, extensions.data()), VK_SUCCESS);
    bool debugUtilsAvailable = false;
    bool portabilityAvailable = false;
    for (const auto& extension: extensions) {
        debugUtilsAvailable |= std::strcmp(extension.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
        portabilityAvailable |=
                std::strcmp(extension.extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0;
    }
    if (requireVulkan) {
        ASSERT_TRUE(validationAvailable && debugUtilsAvailable) << "Vulkan validation with debug-utils is required";
    }
    const char* validationLayer = "VK_LAYER_KHRONOS_validation";

    std::vector<const char*> enabledExtensions{VK_KHR_SURFACE_EXTENSION_NAME};
    if (debugUtilsAvailable) {
        enabledExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    if (portabilityAvailable) {
        enabledExtensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    }
    VkInstanceCreateInfo instanceInfo{};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.flags = portabilityAvailable ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0U;
    instanceInfo.pApplicationInfo = &app;
    instanceInfo.enabledLayerCount = validationAvailable ? 1U : 0U;
    instanceInfo.ppEnabledLayerNames = validationAvailable ? &validationLayer : nullptr;
    instanceInfo.enabledExtensionCount = static_cast<std::uint32_t>(enabledExtensions.size());
    instanceInfo.ppEnabledExtensionNames = enabledExtensions.data();
    const VkResult instanceResult = vkCreateInstance(&instanceInfo, nullptr, &instance.Instance);
    if (instanceResult == VK_ERROR_INCOMPATIBLE_DRIVER) {
        ASSERT_FALSE(requireVulkan) << "Vulkan ICD is required";
        GTEST_SKIP() << "No Vulkan ICD";
    }
    ASSERT_EQ(instanceResult, VK_SUCCESS);
    volkLoadInstance(instance.Instance);
    if (validationAvailable && debugUtilsAvailable) {
        VkDebugUtilsMessengerCreateInfoEXT messengerInfo{};
        messengerInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        messengerInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        messengerInfo.pfnUserCallback = CountValidationErrors;
        messengerInfo.pUserData = &instance.ValidationErrors;
        ASSERT_EQ(vkCreateDebugUtilsMessengerEXT(instance.Instance, &messengerInfo, nullptr, &instance.Messenger),
                  VK_SUCCESS);
    }

    std::uint32_t deviceCount = 0;
    ASSERT_EQ(vkEnumeratePhysicalDevices(instance.Instance, &deviceCount, nullptr), VK_SUCCESS);
    if (deviceCount == 0) {
        ASSERT_FALSE(requireVulkan) << "Vulkan device is required";
        GTEST_SKIP() << "No Vulkan physical or software device";
    }
    std::vector<VkPhysicalDevice> devices(deviceCount);
    ASSERT_EQ(vkEnumeratePhysicalDevices(instance.Instance, &deviceCount, devices.data()), VK_SUCCESS);
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    std::uint32_t queueFamily = UINT32_MAX;
    for (const VkPhysicalDevice candidate: devices) {
        std::uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
        for (std::uint32_t index = 0; index < familyCount; ++index) {
            if ((families[index].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                physicalDevice = candidate;
                queueFamily = index;
                break;
            }
        }
        if (physicalDevice != VK_NULL_HANDLE) {
            break;
        }
    }
    if (physicalDevice == VK_NULL_HANDLE) {
        ASSERT_FALSE(requireVulkan) << "Graphics+compute queue is required";
        GTEST_SKIP() << "No graphics+compute queue";
    }
    VkPhysicalDeviceVulkan12Features available12{};
    available12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan13Features available13{};
    available13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    available13.pNext = &available12;
    VkPhysicalDeviceFeatures2 available{};
    available.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    available.pNext = &available13;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &available);
    if (available13.synchronization2 != VK_TRUE || available13.dynamicRendering != VK_TRUE ||
        available12.timelineSemaphore != VK_TRUE) {
        ASSERT_FALSE(requireVulkan) << "Sync2, dynamic rendering and timeline semaphores are required";
        GTEST_SKIP() << "Sync2, dynamic rendering or timeline semaphores unavailable";
    }
    std::uint32_t deviceExtensionCount = 0;
    ASSERT_EQ(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &deviceExtensionCount, nullptr),
              VK_SUCCESS);
    std::vector<VkExtensionProperties> deviceExtensions(deviceExtensionCount);
    ASSERT_EQ(vkEnumerateDeviceExtensionProperties(physicalDevice,
                                                   nullptr,
                                                   &deviceExtensionCount,
                                                   deviceExtensions.data()),
              VK_SUCCESS);
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    NVulkan::VulkanPhysicalDeviceSelection selected{};
    selected.Handle = physicalDevice;
    selected.GraphicsQueueFamilyIndex = queueFamily;
    selected.PresentQueueFamilyIndex = queueFamily;
    auto& caps = selected.Capabilities;
    caps.Features = {.TimelineSemaphore = true, .Synchronization2 = true, .DynamicRendering = true};
    caps.QueueFamilies = {{.Index = queueFamily, .QueueCount = 1, .Graphics = true, .Compute = true}};
    caps.MaxComputeWorkGroupCount = {properties.limits.maxComputeWorkGroupCount[0],
                                     properties.limits.maxComputeWorkGroupCount[1],
                                     properties.limits.maxComputeWorkGroupCount[2]};
    for (const auto& extension: deviceExtensions) {
        caps.Extensions.emplace_back(extension.extensionName);
    }
    device = std::make_unique<NVulkan::VulkanDevice>(selected);
    fixture.Device = device->GetHandle();
    NVulkan::VulkanSubmissionManager submissions{*device};
    NVulkan::VulkanFrameContextRing frames{submissions, 1};

    VkBufferCreateInfo storageInfo{};
    storageInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    storageInfo.size = 16;
    storageInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    storageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ASSERT_EQ(vkCreateBuffer(fixture.Device, &storageInfo, nullptr, &fixture.Storage), VK_SUCCESS);
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(fixture.Device, fixture.Storage, &requirements);
    std::uint32_t typeIndex =
            FindMemoryType(physicalDevice,
                           requirements.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    ASSERT_NE(typeIndex, UINT32_MAX);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = typeIndex;
    ASSERT_EQ(vkAllocateMemory(fixture.Device, &allocation, nullptr, &fixture.StorageMemory), VK_SUCCESS);
    ASSERT_EQ(vkBindBufferMemory(fixture.Device, fixture.Storage, fixture.StorageMemory, 0), VK_SUCCESS);

    VkBufferCreateInfo readbackInfo{};
    readbackInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    readbackInfo.size = 4;
    readbackInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    readbackInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ASSERT_EQ(vkCreateBuffer(fixture.Device, &readbackInfo, nullptr, &fixture.Readback), VK_SUCCESS);
    vkGetBufferMemoryRequirements(fixture.Device, fixture.Readback, &requirements);
    typeIndex = FindMemoryType(physicalDevice,
                               requirements.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    ASSERT_NE(typeIndex, UINT32_MAX);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = typeIndex;
    ASSERT_EQ(vkAllocateMemory(fixture.Device, &allocation, nullptr, &fixture.ReadbackMemory), VK_SUCCESS);
    ASSERT_EQ(vkBindBufferMemory(fixture.Device, fixture.Readback, fixture.ReadbackMemory, 0), VK_SUCCESS);

    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {1, 1, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ASSERT_EQ(vkCreateImage(fixture.Device, &imageInfo, nullptr, &fixture.Color), VK_SUCCESS);
    vkGetImageMemoryRequirements(fixture.Device, fixture.Color, &requirements);
    typeIndex = FindMemoryType(physicalDevice, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (typeIndex == UINT32_MAX) {
        typeIndex = FindMemoryType(physicalDevice, requirements.memoryTypeBits, 0);
    }
    ASSERT_NE(typeIndex, UINT32_MAX);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = typeIndex;
    ASSERT_EQ(vkAllocateMemory(fixture.Device, &allocation, nullptr, &fixture.ColorMemory), VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(fixture.Device, fixture.Color, fixture.ColorMemory, 0), VK_SUCCESS);
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = fixture.Color;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    ASSERT_EQ(vkCreateImageView(fixture.Device, &viewInfo, nullptr, &fixture.ColorView), VK_SUCCESS);

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo setInfo{};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    setInfo.bindingCount = 1;
    setInfo.pBindings = &binding;
    ASSERT_EQ(vkCreateDescriptorSetLayout(fixture.Device, &setInfo, nullptr, &fixture.SetLayout), VK_SUCCESS);
    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    ASSERT_EQ(vkCreateDescriptorPool(fixture.Device, &poolInfo, nullptr, &fixture.DescriptorPool), VK_SUCCESS);
    VkDescriptorSetAllocateInfo setAllocation{};
    setAllocation.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setAllocation.descriptorPool = fixture.DescriptorPool;
    setAllocation.descriptorSetCount = 1;
    setAllocation.pSetLayouts = &fixture.SetLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    ASSERT_EQ(vkAllocateDescriptorSets(fixture.Device, &setAllocation, &set), VK_SUCCESS);
    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &fixture.SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(fixture.Device, &layoutInfo, nullptr, &fixture.PipelineLayout), VK_SUCCESS);

    fixture.ComputeShader = MakeShaderModule(fixture.Device, NTest::COMPUTE_WORDS.data(), NTest::COMPUTE_WORDS.size());
    fixture.VertexShader = MakeShaderModule(fixture.Device, NTest::VERTEX_WORDS.data(), NTest::VERTEX_WORDS.size());
    fixture.FragmentShader =
            MakeShaderModule(fixture.Device, NTest::FRAGMENT_WORDS.data(), NTest::FRAGMENT_WORDS.size());
    ASSERT_NE(fixture.ComputeShader, VK_NULL_HANDLE);
    ASSERT_NE(fixture.VertexShader, VK_NULL_HANDLE);
    ASSERT_NE(fixture.FragmentShader, VK_NULL_HANDLE);
    VkPipelineShaderStageCreateInfo computeStage{};
    computeStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    computeStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    computeStage.module = fixture.ComputeShader;
    computeStage.pName = "main";
    VkComputePipelineCreateInfo computeInfo{};
    computeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    computeInfo.stage = computeStage;
    computeInfo.layout = fixture.PipelineLayout;
    ASSERT_EQ(vkCreateComputePipelines(fixture.Device,
                                       VK_NULL_HANDLE,
                                       1,
                                       &computeInfo,
                                       nullptr,
                                       &fixture.ComputePipeline),
              VK_SUCCESS);

    auto vertexStage = computeStage;
    vertexStage.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vertexStage.module = fixture.VertexShader;
    auto fragmentStage = computeStage;
    fragmentStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragmentStage.module = fixture.FragmentShader;
    const std::array graphicsStages{vertexStage, fragmentStage};
    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport viewport{0, 0, 1, 1, 0, 1};
    const VkRect2D scissor{{0, 0}, {1, 1}};
    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0F;
    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blendState{};
    blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blendState.attachmentCount = 1;
    blendState.pAttachments = &blend;
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    renderingInfo.colorAttachmentCount = 1;
    renderingInfo.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo graphicsInfo{};
    graphicsInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    graphicsInfo.pNext = &renderingInfo;
    graphicsInfo.stageCount = static_cast<std::uint32_t>(graphicsStages.size());
    graphicsInfo.pStages = graphicsStages.data();
    graphicsInfo.pVertexInputState = &vertexInput;
    graphicsInfo.pInputAssemblyState = &assembly;
    graphicsInfo.pViewportState = &viewportState;
    graphicsInfo.pRasterizationState = &raster;
    graphicsInfo.pMultisampleState = &multisample;
    graphicsInfo.pColorBlendState = &blendState;
    graphicsInfo.layout = fixture.PipelineLayout;
    ASSERT_EQ(vkCreateGraphicsPipelines(fixture.Device,
                                        VK_NULL_HANDLE,
                                        1,
                                        &graphicsInfo,
                                        nullptr,
                                        &fixture.GraphicsPipeline),
              VK_SUCCESS);

    const NVulkan::VulkanFrameContextAcquire frame{.FrameIndex = 0, .FrameSlotIndex = 0};
    auto* context = frames.TryAcquire(frame, [&](std::uint64_t value) { return submissions.IsCompleted({value}); });
    ASSERT_NE(context, nullptr);
    NVulkan::VulkanResourceStateTracker published;
    EXPECT_THROW((void)frames.SubmitComputeRecording(
                         frame,
                         submissions,
                         published,
                         [&](auto& recording) {
                             (void)recording.States().TransitionBuffer(
                                     {fixture.Storage, 0, 16, NVulkan::EVulkanResourceUsage::COMPUTE_STORAGE_WRITE});
                             throw std::logic_error("intentional recording abort");
                         }),
                 std::logic_error);
    EXPECT_FALSE(published.GetBufferState(fixture.Storage, 0, 16).has_value());
    ASSERT_NE(frames.TryAcquire(frame, {}), nullptr);
    VkSemaphoreTypeCreateInfo timeline{};
    timeline.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo gateInfo{};
    gateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    gateInfo.pNext = &timeline;
    ASSERT_EQ(vkCreateSemaphore(fixture.Device, &gateInfo, nullptr, &fixture.Gate), VK_SUCCESS);
    VkSemaphoreSubmitInfo wait{};
    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    wait.semaphore = fixture.Gate;
    wait.value = 1;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    const std::vector waits{wait};
    const NVulkan::VulkanComputeDomain domain{fixture.Device,
                                              device->GetGraphicsCapabilities().DeviceEpoch,
                                              queueFamily};
    auto pipelineOwner = std::make_shared<FixturePipelineOwner>(domain, fixtureOwner);
    std::weak_ptr<FixturePipelineOwner> pipelineLifetime = pipelineOwner;
    const auto descriptorOwner = std::make_shared<FixtureDescriptorOwner>(domain, fixtureOwner, set);
    const auto recordCompute = [&](NVulkan::VulkanComputeRecording& recording) {
        NVulkan::VulkanComputeScope compute{recording};
        compute.BindPipeline(pipelineOwner->Resolve());
        compute.BindDescriptorSet(0, descriptorOwner->Resolve());
        compute.UseBuffer(fixture.Storage, 0, 16, NVulkan::EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
        compute.Dispatch(1, 1, 1);
        compute.End();
    };
    for (const auto workers: std::array<std::size_t, 2>{1, 8}) {
        NCommon::TaskSystem scheduler{workers};
        NVulkan::VulkanFrameContextRing workerFrames{submissions, 1, &scheduler};
        const auto* acquired = workerFrames.TryAcquire(frame, {});
        ASSERT_NE(acquired, nullptr);
        EXPECT_EQ(acquired->GetWorkerCount(), workers);
        const auto workerCompletion = workerFrames.SubmitComputeRecording(
                frame,
                submissions,
                published,
                [&](auto& recording) {
                    EXPECT_TRUE(NCommon::TaskSystem::IsCurrentThreadWorker());
                    recordCompute(recording);
                },
                {},
                NVulkan::VulkanFrameContextRing::EComputeLane::WORKER);
        submissions.Wait(workerCompletion, UINT64_MAX);
        submissions.ReleaseCompleted();
        EXPECT_TRUE(published.GetBufferState(fixture.Storage, 0, 16).has_value());
    }
    NVulkan::VulkanSubmissionManager foreignTimeline{*device};
    EXPECT_THROW((void)frames.SubmitComputeRecording(frame, foreignTimeline, published, recordCompute),
                 NCommon::Exception);
    std::thread foreignOwner{[&] {
        EXPECT_THROW((void)frames.SubmitComputeRecording(frame, submissions, published, recordCompute),
                     NCommon::Exception);
    }};
    foreignOwner.join();
    const auto completion = frames.SubmitComputeRecording(
            frame,
            submissions,
            published,
            [&](auto& recording) {
                const VkCommandBuffer commands = recording.Commands();
                recordCompute(recording);
                pipelineOwner.reset();
                EXPECT_FALSE(pipelineLifetime.expired());
                const auto beforeAcceptance = published.GetBufferState(fixture.Storage, 0, 16);
                EXPECT_EQ(beforeAcceptance.value_or(NVulkan::VulkanBufferState{}).AccessMask,
                          VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
                auto& states = recording.States();
                const auto storageBarrier = states.TransitionBuffer(
                        {fixture.Storage, 0, 16, NVulkan::EVulkanResourceUsage::GRAPHICS_STORAGE_READ});
                if (!storageBarrier.has_value()) {
                    throw std::logic_error("Missing compute-to-graphics barrier");
                }
                NVulkan::RecordVulkanResourceBarrier(commands, *storageBarrier);
                VkImageSubresourceRange colorRange{};
                colorRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                colorRange.levelCount = 1;
                colorRange.layerCount = 1;
                const auto toColor = states.TransitionImage(
                        {fixture.Color, NVulkan::EVulkanResourceUsage::ColorAttachmentWrite, colorRange});
                if (!toColor.has_value()) {
                    throw std::logic_error("Missing color barrier");
                }
                NVulkan::RecordVulkanResourceBarrier(commands, *toColor);
                const std::array attachments{NVulkan::VulkanColorAttachment{.View = fixture.ColorView}};
                {
                    const NVulkan::VulkanRenderingScope rendering{recording, {{0, 0}, {1, 1}}, attachments};
                    EXPECT_THROW((NVulkan::VulkanComputeScope{recording}), NCommon::Exception);
                    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, fixture.GraphicsPipeline);
                    vkCmdBindDescriptorSets(commands,
                                            VK_PIPELINE_BIND_POINT_GRAPHICS,
                                            fixture.PipelineLayout,
                                            0,
                                            1,
                                            &set,
                                            0,
                                            nullptr);
                    vkCmdDraw(commands, 3, 1, 0, 0);
                }
                const auto toCopy = states.TransitionImage(
                        {fixture.Color, NVulkan::EVulkanResourceUsage::TransferRead, colorRange});
                if (!toCopy.has_value()) {
                    throw std::logic_error("Missing copy barrier");
                }
                NVulkan::RecordVulkanResourceBarrier(commands, *toCopy);
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {1, 1, 1};
                vkCmdCopyImageToBuffer(commands,
                                       fixture.Color,
                                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       fixture.Readback,
                                       1,
                                       &copy);
            },
            waits);
    const auto accepted = published.GetBufferState(fixture.Storage, 0, 16);
    EXPECT_EQ(accepted.value_or(NVulkan::VulkanBufferState{}).AccessMask, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    submissions.ReleaseCompleted();
    EXPECT_FALSE(pipelineLifetime.expired());
    EXPECT_EQ(frames.TryAcquire({1, 0}, [](std::uint64_t) { return true; }), nullptr);
    VkSemaphoreSignalInfo signal{};
    signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
    signal.semaphore = fixture.Gate;
    signal.value = 1;
    if (vkSignalSemaphore(fixture.Device, &signal) != VK_SUCCESS) {
        std::terminate(); // The submitted test wait can no longer be drained safely.
    }
    submissions.Wait(completion, UINT64_MAX);
    EXPECT_FALSE(pipelineLifetime.expired());
    submissions.ReleaseCompleted();
    EXPECT_TRUE(pipelineLifetime.expired());
    void* mapped = nullptr;
    ASSERT_EQ(vkMapMemory(fixture.Device, fixture.ReadbackMemory, 0, 4, 0, &mapped), VK_SUCCESS);
    const auto* pixel = static_cast<const std::uint8_t*>(mapped);
    EXPECT_NEAR(pixel[0], 64, 1);
    EXPECT_NEAR(pixel[1], 128, 1);
    EXPECT_NEAR(pixel[2], 191, 1);
    EXPECT_EQ(pixel[3], 255);
    vkUnmapMemory(fixture.Device, fixture.ReadbackMemory);
    EXPECT_EQ(instance.ValidationErrors, 0) << "Vulkan validation reported errors";
}

} // namespace

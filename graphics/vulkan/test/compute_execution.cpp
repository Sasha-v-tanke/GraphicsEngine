#include "compute_execution_shaders.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <graphics/vulkan/compute_scope.h>
#include <graphics/vulkan/rendering_scope.h>
#include <gtest/gtest.h>

namespace {

// GLSL used for the embedded SPIR-V fixture:
// compute.comp: layout(local_size_x=1) in; layout(set=0,binding=0) buffer B { vec4 value; } b;
//               void main() { b.value=vec4(0.25,0.5,0.75,1.0); }
// screen.vert:  a full-screen triangle generated from gl_VertexIndex.
// color.frag:   layout(set=0,binding=0) readonly buffer B { vec4 value; } b;
//               layout(location=0) out vec4 color; void main() { color=b.value; }
// No runtime compiler or public ComputePipelineDescriptor is involved.
struct ComputeExecutionFixture {
    VkInstance Instance = VK_NULL_HANDLE;
    VkDevice Device = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT DebugMessenger = VK_NULL_HANDLE;
    std::atomic<int> ValidationErrors = 0;
    VkCommandPool CommandPool = VK_NULL_HANDLE;
    VkFence Fence = VK_NULL_HANDLE;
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
            vkDestroyFence(Device, Fence, nullptr);
            vkDestroyCommandPool(Device, CommandPool, nullptr);
            vkDestroyDevice(Device, nullptr);
        }
        if (Instance != VK_NULL_HANDLE) {
            if (DebugMessenger != VK_NULL_HANDLE) {
                vkDestroyDebugUtilsMessengerEXT(Instance, DebugMessenger, nullptr);
            }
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
    const VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = count * sizeof(std::uint32_t),
                                        .pCode = words};
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return module;
}

TEST(VulkanComputeExecution, ComputeWritesAndGraphicsReadsVerifiedPixel) {
    if (volkInitialize() != VK_SUCCESS) {
        GTEST_SKIP() << "Vulkan loader unavailable";
    }
    ComputeExecutionFixture fixture;
    const VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                .pApplicationName = "ComputeExecutionTest",
                                .apiVersion = VK_API_VERSION_1_3};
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
    const char* validationLayer = "VK_LAYER_KHRONOS_validation";
    const std::array instanceExtensions{VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
                                        VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME};
    const std::uint32_t enabledExtensionCount =
            static_cast<std::uint32_t>(debugUtilsAvailable) + static_cast<std::uint32_t>(portabilityAvailable);
    std::array<const char*, 2> enabledExtensions{};
    if (debugUtilsAvailable) {
        enabledExtensions[0] = instanceExtensions[0];
    }
    if (portabilityAvailable) {
        enabledExtensions[debugUtilsAvailable ? 1 : 0] = instanceExtensions[1];
    }
    const VkInstanceCreateInfo instanceInfo{
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .flags = portabilityAvailable ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0U,
            .pApplicationInfo = &app,
            .enabledLayerCount = validationAvailable ? 1U : 0U,
            .ppEnabledLayerNames = validationAvailable ? &validationLayer : nullptr,
            .enabledExtensionCount = enabledExtensionCount,
            .ppEnabledExtensionNames = enabledExtensions.data()};
    const VkResult instanceResult = vkCreateInstance(&instanceInfo, nullptr, &fixture.Instance);
    if (instanceResult == VK_ERROR_INCOMPATIBLE_DRIVER) {
        GTEST_SKIP() << "No Vulkan ICD";
    }
    ASSERT_EQ(instanceResult, VK_SUCCESS);
    volkLoadInstance(fixture.Instance);
    if (validationAvailable && debugUtilsAvailable) {
        const VkDebugUtilsMessengerCreateInfoEXT messengerInfo{
                .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
                .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
                .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
                .pfnUserCallback = CountValidationErrors,
                .pUserData = &fixture.ValidationErrors};
        ASSERT_EQ(vkCreateDebugUtilsMessengerEXT(fixture.Instance, &messengerInfo, nullptr, &fixture.DebugMessenger),
                  VK_SUCCESS);
    }

    std::uint32_t deviceCount = 0;
    ASSERT_EQ(vkEnumeratePhysicalDevices(fixture.Instance, &deviceCount, nullptr), VK_SUCCESS);
    if (deviceCount == 0) {
        GTEST_SKIP() << "No Vulkan physical or software device";
    }
    std::vector<VkPhysicalDevice> devices(deviceCount);
    ASSERT_EQ(vkEnumeratePhysicalDevices(fixture.Instance, &deviceCount, devices.data()), VK_SUCCESS);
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
        GTEST_SKIP() << "No graphics+compute queue";
    }
    VkPhysicalDeviceVulkan13Features available13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 available{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &available13};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &available);
    if (available13.synchronization2 != VK_TRUE || available13.dynamicRendering != VK_TRUE) {
        GTEST_SKIP() << "Sync2 or dynamic rendering unavailable";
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
    bool portabilitySubsetAvailable = false;
    for (const auto& extension: deviceExtensions) {
        portabilitySubsetAvailable |= std::strcmp(extension.extensionName, "VK_KHR_portability_subset") == 0;
    }
    const char* portabilitySubset = "VK_KHR_portability_subset";
    const float priority = 1.0F;
    const VkDeviceQueueCreateInfo queueInfo{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                            .queueFamilyIndex = queueFamily,
                                            .queueCount = 1,
                                            .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features enabled13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                               .synchronization2 = VK_TRUE,
                                               .dynamicRendering = VK_TRUE};
    const VkDeviceCreateInfo deviceInfo{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                        .pNext = &enabled13,
                                        .queueCreateInfoCount = 1,
                                        .pQueueCreateInfos = &queueInfo,
                                        .enabledExtensionCount = portabilitySubsetAvailable ? 1U : 0U,
                                        .ppEnabledExtensionNames =
                                                portabilitySubsetAvailable ? &portabilitySubset : nullptr};
    ASSERT_EQ(vkCreateDevice(physicalDevice, &deviceInfo, nullptr, &fixture.Device), VK_SUCCESS);
    volkLoadDevice(fixture.Device);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(fixture.Device, queueFamily, 0, &queue);
    ASSERT_NE(queue, VK_NULL_HANDLE);
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);

    const VkBufferCreateInfo storageInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                         .size = 16,
                                         .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                         .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    ASSERT_EQ(vkCreateBuffer(fixture.Device, &storageInfo, nullptr, &fixture.Storage), VK_SUCCESS);
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(fixture.Device, fixture.Storage, &requirements);
    std::uint32_t typeIndex =
            FindMemoryType(physicalDevice,
                           requirements.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    ASSERT_NE(typeIndex, UINT32_MAX);
    VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                    .allocationSize = requirements.size,
                                    .memoryTypeIndex = typeIndex};
    ASSERT_EQ(vkAllocateMemory(fixture.Device, &allocation, nullptr, &fixture.StorageMemory), VK_SUCCESS);
    ASSERT_EQ(vkBindBufferMemory(fixture.Device, fixture.Storage, fixture.StorageMemory, 0), VK_SUCCESS);

    const VkBufferCreateInfo readbackInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                          .size = 4,
                                          .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                          .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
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

    const VkImageCreateInfo imageInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                      .imageType = VK_IMAGE_TYPE_2D,
                                      .format = VK_FORMAT_R8G8B8A8_UNORM,
                                      .extent = {1, 1, 1},
                                      .mipLevels = 1,
                                      .arrayLayers = 1,
                                      .samples = VK_SAMPLE_COUNT_1_BIT,
                                      .tiling = VK_IMAGE_TILING_OPTIMAL,
                                      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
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
    const VkImageViewCreateInfo viewInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = fixture.Color,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1}};
    ASSERT_EQ(vkCreateImageView(fixture.Device, &viewInfo, nullptr, &fixture.ColorView), VK_SUCCESS);

    const VkDescriptorSetLayoutBinding binding{.binding = 0,
                                               .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               .descriptorCount = 1,
                                               .stageFlags =
                                                       VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT};
    const VkDescriptorSetLayoutCreateInfo setInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                  .bindingCount = 1,
                                                  .pBindings = &binding};
    ASSERT_EQ(vkCreateDescriptorSetLayout(fixture.Device, &setInfo, nullptr, &fixture.SetLayout), VK_SUCCESS);
    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    const VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                              .maxSets = 1,
                                              .poolSizeCount = 1,
                                              .pPoolSizes = &poolSize};
    ASSERT_EQ(vkCreateDescriptorPool(fixture.Device, &poolInfo, nullptr, &fixture.DescriptorPool), VK_SUCCESS);
    const VkDescriptorSetAllocateInfo setAllocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                    .descriptorPool = fixture.DescriptorPool,
                                                    .descriptorSetCount = 1,
                                                    .pSetLayouts = &fixture.SetLayout};
    VkDescriptorSet set = VK_NULL_HANDLE;
    ASSERT_EQ(vkAllocateDescriptorSets(fixture.Device, &setAllocation, &set), VK_SUCCESS);
    const VkDescriptorBufferInfo descriptorBuffer{fixture.Storage, 0, 16};
    const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                     .dstSet = set,
                                     .dstBinding = 0,
                                     .descriptorCount = 1,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                     .pBufferInfo = &descriptorBuffer};
    vkUpdateDescriptorSets(fixture.Device, 1, &write, 0, nullptr);
    const VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                .setLayoutCount = 1,
                                                .pSetLayouts = &fixture.SetLayout};
    ASSERT_EQ(vkCreatePipelineLayout(fixture.Device, &layoutInfo, nullptr, &fixture.PipelineLayout), VK_SUCCESS);

    fixture.ComputeShader = MakeShaderModule(fixture.Device, NTest::COMPUTE_WORDS.data(), NTest::COMPUTE_WORDS.size());
    fixture.VertexShader = MakeShaderModule(fixture.Device, NTest::VERTEX_WORDS.data(), NTest::VERTEX_WORDS.size());
    fixture.FragmentShader =
            MakeShaderModule(fixture.Device, NTest::FRAGMENT_WORDS.data(), NTest::FRAGMENT_WORDS.size());
    ASSERT_NE(fixture.ComputeShader, VK_NULL_HANDLE);
    ASSERT_NE(fixture.VertexShader, VK_NULL_HANDLE);
    ASSERT_NE(fixture.FragmentShader, VK_NULL_HANDLE);
    const VkPipelineShaderStageCreateInfo computeStage{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                       .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                       .module = fixture.ComputeShader,
                                                       .pName = "main"};
    const VkComputePipelineCreateInfo computeInfo{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                                  .stage = computeStage,
                                                  .layout = fixture.PipelineLayout};
    ASSERT_EQ(vkCreateComputePipelines(fixture.Device,
                                       VK_NULL_HANDLE,
                                       1,
                                       &computeInfo,
                                       nullptr,
                                       &fixture.ComputePipeline),
              VK_SUCCESS);

    const std::array graphicsStages{
            VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            .stage = VK_SHADER_STAGE_VERTEX_BIT,
                                            .module = fixture.VertexShader,
                                            .pName = "main"},
            VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                                            .module = fixture.FragmentShader,
                                            .pName = "main"}};
    const VkPipelineVertexInputStateCreateInfo vertexInput{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkViewport viewport{0, 0, 1, 1, 0, 1};
    const VkRect2D scissor{{0, 0}, {1, 1}};
    const VkPipelineViewportStateCreateInfo viewportState{.sType =
                                                                  VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                          .viewportCount = 1,
                                                          .pViewports = &viewport,
                                                          .scissorCount = 1,
                                                          .pScissors = &scissor};
    const VkPipelineRasterizationStateCreateInfo raster{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
            .lineWidth = 1.0F};
    const VkPipelineMultisampleStateCreateInfo multisample{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState blend{.colorWriteMask =
                                                            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    const VkPipelineColorBlendStateCreateInfo blendState{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &blend};
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    const VkPipelineRenderingCreateInfo renderingInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                                      .colorAttachmentCount = 1,
                                                      .pColorAttachmentFormats = &format};
    const VkGraphicsPipelineCreateInfo graphicsInfo{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                                    .pNext = &renderingInfo,
                                                    .stageCount = static_cast<std::uint32_t>(graphicsStages.size()),
                                                    .pStages = graphicsStages.data(),
                                                    .pVertexInputState = &vertexInput,
                                                    .pInputAssemblyState = &assembly,
                                                    .pViewportState = &viewportState,
                                                    .pRasterizationState = &raster,
                                                    .pMultisampleState = &multisample,
                                                    .pColorBlendState = &blendState,
                                                    .layout = fixture.PipelineLayout};
    ASSERT_EQ(vkCreateGraphicsPipelines(fixture.Device,
                                        VK_NULL_HANDLE,
                                        1,
                                        &graphicsInfo,
                                        nullptr,
                                        &fixture.GraphicsPipeline),
              VK_SUCCESS);

    const VkCommandPoolCreateInfo commandPoolInfo{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                                  .queueFamilyIndex = queueFamily};
    ASSERT_EQ(vkCreateCommandPool(fixture.Device, &commandPoolInfo, nullptr, &fixture.CommandPool), VK_SUCCESS);
    const VkCommandBufferAllocateInfo commandAllocation{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                        .commandPool = fixture.CommandPool,
                                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                        .commandBufferCount = 1};
    VkCommandBuffer commands = VK_NULL_HANDLE;
    ASSERT_EQ(vkAllocateCommandBuffers(fixture.Device, &commandAllocation, &commands), VK_SUCCESS);
    const VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    ASSERT_EQ(vkBeginCommandBuffer(commands, &begin), VK_SUCCESS);
    NVulkan::VulkanResourceStateTracker states;
    const NGraphics::GraphicsShaderComputeCapabilities limits{
            .Compute = true,
            .MaxComputeWorkGroupCountX = properties.limits.maxComputeWorkGroupCount[0],
            .MaxComputeWorkGroupCountY = properties.limits.maxComputeWorkGroupCount[1],
            .MaxComputeWorkGroupCountZ = properties.limits.maxComputeWorkGroupCount[2]};
    {
        NVulkan::VulkanComputeScope compute{commands, limits, states};
        const std::array setLayouts{fixture.SetLayout};
        const std::array storageBindings{
                NVulkan::VulkanComputeBufferBinding{.Binding = 0,
                                                    .Buffer = fixture.Storage,
                                                    .Offset = 0,
                                                    .Size = 16,
                                                    .Access = NVulkan::EVulkanResourceUsage::COMPUTE_STORAGE_WRITE}};
        compute.BindPipeline(fixture.ComputePipeline, fixture.PipelineLayout, setLayouts);
        compute.BindDescriptorSet(0, {.Set = set, .Layout = fixture.SetLayout, .Buffers = storageBindings});
        compute.UseBuffer(fixture.Storage, 0, 16, NVulkan::EVulkanResourceUsage::COMPUTE_STORAGE_WRITE);
        compute.Dispatch(1, 1, 1);
        compute.End();
    }
    const auto storageBarrier =
            states.TransitionBuffer({fixture.Storage, 0, 16, NVulkan::EVulkanResourceUsage::GRAPHICS_STORAGE_READ});
    ASSERT_TRUE(storageBarrier.has_value());
    NVulkan::RecordVulkanResourceBarrier(commands, *storageBarrier);
    const VkImageSubresourceRange colorRange{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
    const auto toColor =
            states.TransitionImage({fixture.Color, NVulkan::EVulkanResourceUsage::ColorAttachmentWrite, colorRange});
    ASSERT_TRUE(toColor.has_value());
    NVulkan::RecordVulkanResourceBarrier(commands, *toColor);
    const std::array attachments{NVulkan::VulkanColorAttachment{.View = fixture.ColorView}};
    {
        const NVulkan::VulkanRenderingScope rendering{commands, {.extent = {1, 1}}, attachments};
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
    const auto toCopy =
            states.TransitionImage({fixture.Color, NVulkan::EVulkanResourceUsage::TransferRead, colorRange});
    ASSERT_TRUE(toCopy.has_value());
    NVulkan::RecordVulkanResourceBarrier(commands, *toCopy);
    const VkBufferImageCopy copy{.imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
                                 .imageExtent = {1, 1, 1}};
    vkCmdCopyImageToBuffer(commands, fixture.Color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fixture.Readback, 1, &copy);
    ASSERT_EQ(vkEndCommandBuffer(commands), VK_SUCCESS);
    const VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ASSERT_EQ(vkCreateFence(fixture.Device, &fenceInfo, nullptr, &fixture.Fence), VK_SUCCESS);
    const VkCommandBufferSubmitInfo bufferSubmit{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                                 .commandBuffer = commands};
    const VkSubmitInfo2 submit{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                               .commandBufferInfoCount = 1,
                               .pCommandBufferInfos = &bufferSubmit};
    ASSERT_EQ(vkQueueSubmit2(queue, 1, &submit, fixture.Fence), VK_SUCCESS);
    ASSERT_EQ(vkWaitForFences(fixture.Device, 1, &fixture.Fence, VK_TRUE, UINT64_MAX), VK_SUCCESS);
    void* mapped = nullptr;
    ASSERT_EQ(vkMapMemory(fixture.Device, fixture.ReadbackMemory, 0, 4, 0, &mapped), VK_SUCCESS);
    const auto* pixel = static_cast<const std::uint8_t*>(mapped);
    EXPECT_NEAR(pixel[0], 64, 1);
    EXPECT_NEAR(pixel[1], 128, 1);
    EXPECT_NEAR(pixel[2], 191, 1);
    EXPECT_EQ(pixel[3], 255);
    vkUnmapMemory(fixture.Device, fixture.ReadbackMemory);
    EXPECT_EQ(fixture.ValidationErrors, 0) << "Vulkan validation reported errors";
}

} // namespace

TEST_MODULE(VulkanBackend)

PRIVATE_DEPENDS(
    Engine
    VulkanMemoryAllocator
)

SOURCES(
    upload_layout.cpp
    rendering_scope.cpp
    device.cpp
    frame_context.cpp
    instance.cpp
    physical_device.cpp
    submission_manager.cpp
    swapchain.cpp
)

if (GRAPHICS_ENGINE_BUILD_GLFW)
    PRIVATE_DEPENDS(
        GLFW
    )

    SOURCES(
        glfw_surface.cpp
    )
endif ()

TEST_LABELS(
    heavy
    cpp
    vulkan
)

# Runs in PR CI: deterministic encoder tests plus real compute-to-graphics readback when Vulkan is available.
TEST_MODULE(VulkanComputeExecution)

PRIVATE_DEPENDS(
    VulkanBackend
    VulkanMemoryAllocator
)

SOURCES(
    compute_execution.cpp
    compute_scope.cpp
    readback.cpp
    resource_state.cpp
)

TEST_LABELS(
    medium
    cpp
    vulkan
)

if (GRAPHICS_ENGINE_BUILD_GLFW)
    target_compile_definitions(GraphicsEngineVulkanComputeExecutionTests PRIVATE GRAPHICS_ENGINE_TEST_PRESENTATION_READBACK)
endif ()

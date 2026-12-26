TEST_MODULE(VulkanBackend)

PRIVATE_DEPENDS(
    Engine
    VulkanMemoryAllocator
)

SOURCES(
    transfer/upload_layout.cpp
    command/rendering_scope.cpp
    device/device.cpp
    submission/frame_context.cpp
    device/instance.cpp
    device/physical_device.cpp
    submission/submission_manager.cpp
    presentation/swapchain.cpp
)

if (GRAPHICS_ENGINE_BUILD_GLFW)
    PRIVATE_DEPENDS(
        GLFW
    )

    SOURCES(
        presentation/glfw_surface.cpp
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
    command/compute_execution.cpp
    command/compute_scope.cpp
    transfer/readback.cpp
    resource/resource_state.cpp
)

TEST_LABELS(
    medium
    cpp
    vulkan
)

if (GRAPHICS_ENGINE_BUILD_GLFW)
    target_compile_definitions(GraphicsEngineVulkanComputeExecutionTests PRIVATE GRAPHICS_ENGINE_TEST_PRESENTATION_READBACK)
endif ()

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
    resource_state.cpp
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
)

SOURCES(
    compute_execution.cpp
    compute_scope.cpp
)

TEST_LABELS(
    medium
    cpp
    vulkan
)

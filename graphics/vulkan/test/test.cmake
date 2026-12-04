TEST_MODULE(VulkanBackend)

PRIVATE_DEPENDS(
    Engine
    VulkanMemoryAllocator
)

SOURCES(
    upload_layout.cpp
    compute_scope.cpp
    compute_execution.cpp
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

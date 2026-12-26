MODULE(VulkanBackend)

API(
    descriptor_manager.h
    device.h
    clear_present_path.h
    frame_context.h
    instance.h
    physical_device.h
    resource_conversion.h
    resource_state.h
    submission_manager.h
    swapchain.h
)

SOURCES(
    command/compute_scope.h
    command/compute_scope.cpp
    command/rendering_scope.h
    command/rendering_scope.cpp
    descriptor/descriptor_manager.cpp
    device/device.cpp
    device/instance.cpp
    device/physical_device.cpp
    memory/memory.h
    memory/memory.cpp
    pipeline/graphics_pipeline.h
    pipeline/graphics_pipeline.cpp
    pipeline/pipeline_manager.h
    pipeline/pipeline_manager.cpp
    presentation/clear_present_path.cpp
    presentation/presentation_access.h
    presentation/swapchain.cpp
    resource/resource_conversion.cpp
    resource/resource_state.cpp
    submission/frame_context.cpp
    submission/submission_manager.cpp
    transfer/readback_manager.h
    transfer/readback_manager.cpp
    transfer/upload_layout.h
    transfer/upload_manager.h
    transfer/upload_manager.cpp
)

PUBLIC_DEPENDS(
    Common
    Thread
    Graphics
    Vulkan
)

PRIVATE_DEPENDS(
    VulkanMemoryAllocator
)

if (GRAPHICS_ENGINE_BUILD_GLFW)
    API(
        glfw_surface.h
    )

    SOURCES(
        presentation/glfw_surface.cpp
        presentation/presentation.cpp
    )

    PUBLIC_DEPENDS(
        Window
    )

    PRIVATE_DEPENDS(
        GLFW
    )
endif ()

RECURSE(
    test
)

MODULE(Graphics)

API(
    buffer.h
    completion_point.h
    completion_set.h
    frame_submission.h
    graphics.h
    graphics_capabilities.h
    graphics_config.h
    pipeline_key.h
    graphics_pipeline.h
    shader.h
    image.h
    material.h
    memory_budget.h
    presentation.h
    readback.h
    upload.h
)

SOURCES(
    completion_set.cpp
    graphics.cpp
    readback.cpp
    pipeline_key.cpp
    graphics_pipeline.cpp
    shader.cpp
    material.cpp
)

PUBLIC_DEPENDS(
    Common
    Resources
)

RECURSE(
    backend
    test
)

if (GRAPHICS_ENGINE_BUILD_VULKAN)
    RECURSE(
        vulkan
    )
endif ()

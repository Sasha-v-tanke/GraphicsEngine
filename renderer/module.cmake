MODULE(Renderer)

API(
    standard_graph.h
    render_graph.h
    renderer.h
    render_components.h
    light_components.h
    light_photometry.h
    render_world.h
    view_selection.h
)

SOURCES(
    standard_graph.cpp
    view_projection.h
    execution_validation.h
    execution_validation.cpp
    recording_plan.h
    recording_plan.cpp
    render_graph.cpp
    extraction.cpp
    light_components.cpp
    light_photometry.cpp
    light_photometry_internal.h
    cie_1931_2deg_data.h
    renderer.cpp
)

PUBLIC_DEPENDS(
    Graphics
    Math
    Resources
    Thread
)

PRIVATE_DEPENDS(
    Ecs
    Engine
)

RECURSE(
    test
)

if (GRAPHICS_ENGINE_INSTALL)
    install(FILES "${CMAKE_CURRENT_LIST_DIR}/CIE_1931_2deg_data.LICENSE.md"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/GraphicsEngine")
endif ()

if (GRAPHICS_ENGINE_BUILD_VULKAN AND GRAPHICS_ENGINE_BUILD_GLFW)
    RECURSE(presentation)
endif ()

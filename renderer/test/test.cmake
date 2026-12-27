TEST_SUITE(Renderer)

SOURCES(
    standard_graph.cpp
    recording_plan.cpp
    incremental_extraction.cpp
    resource_readiness.cpp
    execution_validation.cpp
    light_components.cpp
    light_photometry.cpp
    model.cpp
    render_graph.cpp
    render_world.cpp
)

PRIVATE_DEPENDS(
    Renderer
    Ecs
    Engine
    Math
    Resources
    Thread
)

TEST_LABELS(
    small
    cpp
    renderer
)

if (GRAPHICS_ENGINE_INSTALL)
    add_test(
        NAME GraphicsEnginePhotometryInstalled
        COMMAND ${CMAKE_COMMAND}
            "-DENGINE_SOURCE=${PROJECT_SOURCE_DIR}"
            "-DENGINE_BINARY=${PROJECT_BINARY_DIR}"
            "-DTEST_CONFIG=$<CONFIG>"
            "-DTEST_CTEST=${CMAKE_CTEST_COMMAND}"
            "-DTEST_ASAN=${GRAPHICS_ENGINE_ENABLE_ASAN}"
            "-DTEST_UBSAN=${GRAPHICS_ENGINE_ENABLE_UBSAN}"
            -P "${CMAKE_CURRENT_LIST_DIR}/light_photometry_installed.cmake"
    )
    set_tests_properties(GraphicsEnginePhotometryInstalled PROPERTIES LABELS "small;package;renderer" TIMEOUT 180)
endif ()

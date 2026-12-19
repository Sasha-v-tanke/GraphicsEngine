TEST_SUITE(Scene)

SOURCES(
    dynamic_aabb_tree.cpp
    static_bvh.cpp
    bvh_fixture.h
    spatial_bounds.cpp
    entity_ref.cpp
    typed_systems.cpp
    scene.cpp
    identity.cpp
)

PRIVATE_DEPENDS(
    Scene
    Renderer
    Resources
    Graphics
    Engine
)

TEST_LABELS(
    small
    cpp
    scene
)

RECURSE(
    scale
    dynamic_scale
)

if (GRAPHICS_ENGINE_INSTALL)
    add_test(
        NAME GraphicsEngineSceneIdentityInstalled
        COMMAND
            ${CMAKE_COMMAND}
            "-DGRAPHICS_ENGINE_BINARY_DIR=${PROJECT_BINARY_DIR}"
            "-DGRAPHICS_ENGINE_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
            "-DGRAPHICS_ENGINE_TEST_CONFIG=$<CONFIG>"
            "-DGRAPHICS_ENGINE_ENABLE_ASAN=${GRAPHICS_ENGINE_ENABLE_ASAN}"
            "-DGRAPHICS_ENGINE_ENABLE_UBSAN=${GRAPHICS_ENGINE_ENABLE_UBSAN}"
            -P "${CMAKE_CURRENT_LIST_DIR}/identity_installed.cmake"
    )
    set_tests_properties(
        GraphicsEngineSceneIdentityInstalled
        PROPERTIES LABELS "small;package;scene"
    )
endif ()

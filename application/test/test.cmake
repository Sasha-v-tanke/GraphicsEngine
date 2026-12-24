TEST_SUITE(Application)

TEST(Application)

SOURCES(
    view_registry.cpp
    main_executor.cpp
    application.cpp
    runtime_mvp.cpp
    presentation_runtime.cpp
    scene_runtime.cpp
    game_frame_bridge.cpp
    game_application.cpp
    first_3d_game.cpp
    post_update.cpp
    service_manager.cpp
)

PRIVATE_DEPENDS(
    Application
    Engine
)

TEST_LABELS(
    small
    cpp
    application
)

if (GRAPHICS_ENGINE_BUILD_VULKAN AND GRAPHICS_ENGINE_BUILD_GLFW)
    TEST_SUITE(ApplicationPresentation)
    TEST(ApplicationPresentation)
    SOURCES(presentation_heavy.cpp)
    PRIVATE_DEPENDS(Application VulkanBackend GLFW)
    TEST_LABELS(heavy cpp application vulkan)
    set_tests_properties(GraphicsEngineApplicationPresentationTests PROPERTIES TIMEOUT 45
        ENVIRONMENT "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
endif ()

TEST_SUITE(GameAcceptance)
TEST(GameAcceptance)
SOURCES(game_acceptance.cpp)
PRIVATE_DEPENDS(Application Engine)
TEST_LABELS(small cpp application acceptance)
target_compile_definitions(GraphicsEngineGameAcceptanceTests PRIVATE
    GRAPHICS_ENGINE_FIRST_3D_GAME_ASSETS="${PROJECT_SOURCE_DIR}/samples/sample_9_first_3d_game/assets")
set_tests_properties(GraphicsEngineGameAcceptanceTests PROPERTIES TIMEOUT 90)

if (GRAPHICS_ENGINE_INSTALL)
    add_test(
        NAME GraphicsEngineFirst3DGameInstalled
        COMMAND ${CMAKE_COMMAND}
            "-DENGINE_SOURCE=${PROJECT_SOURCE_DIR}"
            "-DENGINE_BINARY=${PROJECT_BINARY_DIR}"
            "-DTEST_CONFIG=$<CONFIG>"
            "-DTEST_CTEST=${CMAKE_CTEST_COMMAND}"
            "-DTEST_ASAN=${GRAPHICS_ENGINE_ENABLE_ASAN}"
            "-DTEST_UBSAN=${GRAPHICS_ENGINE_ENABLE_UBSAN}"
            -P "${CMAKE_CURRENT_LIST_DIR}/first_3d_game_installed.cmake"
    )
    set_tests_properties(GraphicsEngineFirst3DGameInstalled PROPERTIES LABELS "small;package;application" TIMEOUT 300)
endif ()

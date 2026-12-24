cmake_minimum_required(VERSION 3.31)

project(
    GraphicsEnginePackageConsumer
    LANGUAGES CXX
)

if (GRAPHICS_ENGINE_TEST_COMPONENTS)
    find_package(
        GraphicsEngine REQUIRED CONFIG
        COMPONENTS
        ${GRAPHICS_ENGINE_TEST_COMPONENTS}
    )
else ()
    find_package(
        GraphicsEngine REQUIRED CONFIG
    )
endif ()

add_executable(
    GraphicsEnginePackageConsumer
    main.cpp
    game.cpp
)

target_link_libraries(
    GraphicsEnginePackageConsumer
    PRIVATE
    GraphicsEngine::GraphicsEngine
)

if (
    TARGET GraphicsEngine::Window
    OR TARGET GraphicsEngine::Common
    OR TARGET GraphicsEngine::Graphics
    OR TARGET GraphicsEngine::Vulkan
    OR TARGET GraphicsEngine::GLFW
)
    message(FATAL_ERROR
        "GraphicsEngine package exposes module/capability targets as public API"
    )
endif ()

enable_testing()
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../metadata_codegen/fixture" metadata-fixture)

add_test(
    NAME GraphicsEnginePackageConsumerRun
    COMMAND GraphicsEnginePackageConsumer
)

add_executable(
    GraphicsEngineLoggingPackageConsumer
    logging.cpp
)

target_link_libraries(
    GraphicsEngineLoggingPackageConsumer
    PRIVATE
    GraphicsEngine::GraphicsEngine
)

add_test(
    NAME GraphicsEngineLoggingPackageConsumerRun
    COMMAND GraphicsEngineLoggingPackageConsumer
)

# Built explicitly by the package regression; ordinary consumer builds use only the current API.
add_library(GraphicsEngineLegacyCallback OBJECT EXCLUDE_FROM_ALL legacy_callback.cpp)
target_link_libraries(GraphicsEngineLegacyCallback PRIVATE GraphicsEngine::GraphicsEngine)

add_executable(GraphicsEngineCompletionPackageConsumer completion.cpp)
target_link_libraries(GraphicsEngineCompletionPackageConsumer PRIVATE GraphicsEngine::GraphicsEngine)
target_compile_features(GraphicsEngineCompletionPackageConsumer PRIVATE cxx_std_23)
add_test(NAME GraphicsEngineCompletionPackageConsumerRun COMMAND GraphicsEngineCompletionPackageConsumer)

add_executable(GraphicsEngineReadbackPackageConsumer readback.cpp)
target_link_libraries(GraphicsEngineReadbackPackageConsumer PRIVATE GraphicsEngine::GraphicsEngine)
target_compile_features(GraphicsEngineReadbackPackageConsumer PRIVATE cxx_std_23)
add_test(NAME GraphicsEngineReadbackPackageConsumerRun COMMAND GraphicsEngineReadbackPackageConsumer)

add_executable(GraphicsEngineLightsPackageConsumer lights.cpp)
target_link_libraries(GraphicsEngineLightsPackageConsumer PRIVATE GraphicsEngine::GraphicsEngine)
target_compile_features(GraphicsEngineLightsPackageConsumer PRIVATE cxx_std_23)
add_test(NAME GraphicsEngineLightsPackageConsumerRun COMMAND GraphicsEngineLightsPackageConsumer)

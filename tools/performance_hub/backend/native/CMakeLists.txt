cmake_minimum_required(VERSION 3.20)
project(PerformanceHubStorageProbe LANGUAGES CXX)

find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)
get_filename_component(REPOSITORY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
add_executable(GraphicsEnginePerformanceHubStorageProbe
    storage_probe.cpp
    "${REPOSITORY_ROOT}/tools/performance_hub/storage.cpp"
)
target_include_directories(GraphicsEnginePerformanceHubStorageProbe PRIVATE "${REPOSITORY_ROOT}")
target_compile_features(GraphicsEnginePerformanceHubStorageProbe PRIVATE cxx_std_23)
target_link_libraries(GraphicsEnginePerformanceHubStorageProbe PRIVATE SQLite::SQLite3 Threads::Threads)
set_target_properties(GraphicsEnginePerformanceHubStorageProbe PROPERTIES OUTPUT_NAME performance-hub-storage-probe)

add_executable(GraphicsEngineBenchmarkImport
    "${REPOSITORY_ROOT}/tools/performance_hub/import_cli.cpp"
    "${REPOSITORY_ROOT}/tools/performance_hub/storage.cpp"
)
target_include_directories(GraphicsEngineBenchmarkImport PRIVATE "${REPOSITORY_ROOT}")
target_compile_features(GraphicsEngineBenchmarkImport PRIVATE cxx_std_23)
target_link_libraries(GraphicsEngineBenchmarkImport PRIVATE SQLite::SQLite3 Threads::Threads)

add_executable(GraphicsEngineBenchmarkImportTest
    "${REPOSITORY_ROOT}/tools/performance_hub/import_cli.cpp"
    "${REPOSITORY_ROOT}/tools/performance_hub/storage.cpp"
)
target_include_directories(GraphicsEngineBenchmarkImportTest PRIVATE "${REPOSITORY_ROOT}")
target_compile_features(GraphicsEngineBenchmarkImportTest PRIVATE cxx_std_23)
target_link_libraries(GraphicsEngineBenchmarkImportTest PRIVATE SQLite::SQLite3 Threads::Threads)
target_compile_definitions(GraphicsEngineBenchmarkImportTest PRIVATE GRAPHICS_ENGINE_PERFORMANCE_HUB_TESTING=1)

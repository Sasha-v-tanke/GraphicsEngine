cmake_minimum_required(VERSION 3.20)
project(PerformanceHubStorageProbe LANGUAGES CXX)

find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)
get_filename_component(REPOSITORY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
add_executable(performance-hub-storage-probe
    storage_probe.cpp
    "${REPOSITORY_ROOT}/tools/performance_hub/storage.cpp"
)
target_include_directories(performance-hub-storage-probe PRIVATE "${REPOSITORY_ROOT}")
target_compile_features(performance-hub-storage-probe PRIVATE cxx_std_23)
target_link_libraries(performance-hub-storage-probe PRIVATE SQLite::SQLite3 Threads::Threads)

cmake_minimum_required(VERSION 3.31)

project(First3DGame LANGUAGES CXX)

find_package(GraphicsEngine REQUIRED CONFIG)

option(FIRST_3D_GAME_ASSETS_ONLY "Build the CPU asset consumer without GraphPresentation" OFF)

if (NOT FIRST_3D_GAME_ASSETS_ONLY)
    add_executable(First3DGame ../main.cpp)
    target_compile_features(First3DGame PRIVATE cxx_std_23)
    target_link_libraries(First3DGame PRIVATE GraphicsEngine::GraphicsEngine)
endif ()

add_executable(First3DGameAssets assets.cpp)
target_compile_features(First3DGameAssets PRIVATE cxx_std_23)
target_link_libraries(First3DGameAssets PRIVATE GraphicsEngine::GraphicsEngine)

enable_testing()
add_test(NAME First3DGameAssets COMMAND First3DGameAssets "${CMAKE_CURRENT_SOURCE_DIR}/../assets")
add_test(NAME First3DGameMissingObj COMMAND First3DGameAssets "${CMAKE_CURRENT_SOURCE_DIR}/../assets" missing-obj)
add_test(NAME First3DGameMissingPng COMMAND First3DGameAssets "${CMAKE_CURRENT_SOURCE_DIR}/../assets" missing-png)

cmake_minimum_required(VERSION 3.31)

project(First3DGame LANGUAGES CXX)

find_package(GraphicsEngine REQUIRED CONFIG)

add_executable(First3DGame ../main.cpp)
target_compile_features(First3DGame PRIVATE cxx_std_23)
target_link_libraries(First3DGame PRIVATE GraphicsEngine::GraphicsEngine)

enable_testing()
add_test(NAME First3DGameAssets COMMAND First3DGame --check-assets "${CMAKE_CURRENT_SOURCE_DIR}/../assets")

MODULE(AssetPipeline)

API(
    importer.h
    cli.h
    processing.h
    cooking_dag.h
)

SOURCES(importer.cpp cli.cpp processing.cpp cooking_dag.cpp)
set_target_properties(GraphicsEngineAssetPipeline PROPERTIES EXPORT_NAME AssetPipeline)

add_executable(GraphicsEngineAssetPipelineCli "${CMAKE_CURRENT_LIST_DIR}/main.cpp")
_GRAPHICS_ENGINE_APPLY_PROJECT_OPTIONS(GraphicsEngineAssetPipelineCli)
target_compile_features(GraphicsEngineAssetPipelineCli PRIVATE cxx_std_23)
target_link_libraries(GraphicsEngineAssetPipelineCli PRIVATE GraphicsEngineAssetPipeline)
set_target_properties(GraphicsEngineAssetPipelineCli PROPERTIES OUTPUT_NAME graphics-engine-assets)

if (GRAPHICS_ENGINE_INSTALL)
    install(TARGETS GraphicsEngineAssetPipelineCli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif ()

PACKAGE_COMPONENT(AssetPipeline)
RECURSE(test)

TEST_SUITE(GraphPresentation)
SOURCES(automatic_preparation.cpp parallel_recording.cpp presentation.cpp model_visibility.h scene_switching.cpp raster_readback.cpp)
PRIVATE_DEPENDS(Application GraphPresentation Engine Ecs VulkanBackend)
TEST_LABELS(heavy cpp renderer vulkan)
set_tests_properties(GraphicsEngineGraphPresentationTests PROPERTIES TIMEOUT 80
    ENVIRONMENT "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")

function(add_raster_probe name filter)
    add_test(NAME ${name} COMMAND GraphicsEngineGraphPresentationTests "--gtest_filter=${filter}" ${ARGN})
    set_tests_properties(${name} PROPERTIES LABELS "heavy" TIMEOUT 80
        ENVIRONMENT "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
endfunction()

add_raster_probe(GraphRasterOrderAlone "GraphPresentation.ParallelSecondariesPreserve*")
add_raster_probe(GraphRasterWindingAlone "GraphPresentation.TexturedObjCulls*")
add_raster_probe(GraphRasterPair "GraphPresentation.ParallelSecondariesPreserve*:GraphPresentation.TexturedObjCulls*")
add_raster_probe(GraphRasterPairAfterPreparation
    "GraphPresentation.Automatic*:GraphPresentation.ParallelSecondariesPreserve*:GraphPresentation.TexturedObjCulls*")
add_raster_probe(GraphRasterShuffled "GraphPresentation.*" "--gtest_shuffle" "--gtest_random_seed=2718")
add_raster_probe(GraphRasterReadbackAlone "GraphPresentation.OffscreenCubeFaces*")

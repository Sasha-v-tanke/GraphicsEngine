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
foreach(mode IN ITEMS MeshRead MeshFirst DedicatedMesh)
    add_raster_probe("GraphRaster${mode}" "GraphPresentation.OffscreenCubeFaces*")
    set_property(TEST "GraphRaster${mode}" APPEND PROPERTY ENVIRONMENT "GE_RASTER_TRACE_MESH=1")
endforeach()
set_property(TEST GraphRasterMeshFirst APPEND PROPERTY ENVIRONMENT "GE_RASTER_MESH_FIRST=1")
set_property(TEST GraphRasterDedicatedMesh APPEND PROPERTY ENVIRONMENT "GE_RASTER_DEDICATED_MESH=1")
foreach(mode IN ITEMS ConstantFragment WithoutUpload)
    add_raster_probe("GraphRaster${mode}" "GraphPresentation.OffscreenCubeFaces*")
    set_property(TEST "GraphRaster${mode}" APPEND PROPERTY ENVIRONMENT
        "GE_RASTER_TRACE_MESH=1" "GE_RASTER_CONSTANT_FRAGMENT=1")
endforeach()
set_property(TEST GraphRasterWithoutUpload APPEND PROPERTY ENVIRONMENT "GE_RASTER_NO_UPLOAD=1")
foreach(mode IN ITEMS NoCull Passthrough)
    add_raster_probe("GraphRaster${mode}" "GraphPresentation.OffscreenCubeFaces*")
    set_property(TEST "GraphRaster${mode}" APPEND PROPERTY ENVIRONMENT
        "GE_RASTER_TRACE_MESH=1" "GE_RASTER_CONSTANT_FRAGMENT=1")
endforeach()
set_property(TEST GraphRasterNoCull APPEND PROPERTY ENVIRONMENT "GE_RASTER_NO_CULL=1")
set_property(TEST GraphRasterPassthrough APPEND PROPERTY ENVIRONMENT "GE_RASTER_PASSTHROUGH=1")
foreach(role IN ITEMS MESH VERTEX INDEX STAGING)
    add_raster_probe("GraphRasterExactDedicated${role}"
        "GraphPresentation.ParallelSecondariesPreserve*:GraphPresentation.TexturedObjCulls*:GraphPresentation.OffscreenCubeFaces*")
    set_property(TEST "GraphRasterExactDedicated${role}" APPEND PROPERTY ENVIRONMENT
        "GE_RASTER_DEDICATED_${role}=1")
endforeach()

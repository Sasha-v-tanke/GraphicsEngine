TEST_MODULE(Assets)
SOURCES(asset_discovery.cpp asset_meta.cpp asset_ref.cpp asset_registry.cpp dependency_graph.cpp root_identity.cpp runtime_manifest.cpp)
TEST_LABELS(small cpp assets)
set_tests_properties(${GRAPHICS_ENGINE_CURRENT_TARGET} PROPERTIES TIMEOUT 90)

RECURSE(registry_fault)
RECURSE(manifest_fault)

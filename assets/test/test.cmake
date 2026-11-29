TEST_MODULE(Assets)
SOURCES(asset_meta.cpp root_identity.cpp)
TEST_LABELS(small cpp assets)
set_tests_properties(${GRAPHICS_ENGINE_CURRENT_TARGET} PROPERTIES TIMEOUT 30)

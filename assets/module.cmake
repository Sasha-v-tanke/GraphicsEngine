MODULE(Assets)

API(
    asset_id.h
    asset_ref.h
    dependency_graph.h
    runtime_manifest.h
    asset_meta.h
    asset_registry.h
)

SOURCES(asset_discovery.cpp asset_meta.cpp asset_ref.cpp asset_registry.cpp dependency_graph.cpp runtime_manifest.cpp source_fingerprint.cpp)

PUBLIC_DEPENDS(Common Resources)
set_target_properties(GraphicsEngineAssets PROPERTIES EXPORT_NAME Assets)

PACKAGE_COMPONENT(Assets)

RECURSE(test)

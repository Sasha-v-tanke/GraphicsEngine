MODULE(Assets)

API(
    asset_id.h
    asset_meta.h
    asset_registry.h
)

SOURCES(asset_discovery.cpp asset_meta.cpp asset_registry.cpp source_fingerprint.cpp)

PUBLIC_DEPENDS(Common)

RECURSE(test)

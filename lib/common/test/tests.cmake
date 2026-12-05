TEST_SUITE(Common)

SOURCES(
    change_tracker.cpp
    property_descriptor.cpp
    schema_codec.cpp
    type_registry.cpp
    type_registry_gameplay.cpp
    type_registry_assets.cpp
)

PRIVATE_DEPENDS(
    Common
    Scene
)

RECURSE(
    error
    wrapper
)

TEST_LABELS(
    small
    cpp
    common
)

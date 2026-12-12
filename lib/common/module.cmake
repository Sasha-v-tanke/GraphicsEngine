MODULE(Common)

API(
    change_tracker.h
    ecs_property_access.h
    metadata.h
    error/assert.h
    error/error.h
    error/exception.h
    property_access.h
    property_descriptor.h
    resource_use_record.h
    schema_codec.h
    type_registry.h
    value_codec.h
    wrapper/non_copyable.h
    wrapper/non_transferable.h
)

SOURCES(
    change_tracker.cpp
    property_access.cpp
    property_descriptor.cpp
    schema_codec.cpp
    type_registry.cpp
    value_codec.cpp
)

RECURSE(
    error
    wrapper
    test
)

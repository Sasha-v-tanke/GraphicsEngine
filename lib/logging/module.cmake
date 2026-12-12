MODULE(Logging)

API(
    logger.h
    sinks.h
)

PUBLIC_DEPENDS(
    Common
)

SOURCES(
    logger.cpp
    sinks.cpp
)

RECURSE(
    test
)

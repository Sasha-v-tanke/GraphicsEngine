BENCHMARK(Traversal)

SOURCES(
    acceptance.cpp
    adaptive.cpp
    transforms.cpp
    query.cpp
    workload.cpp
    workload.h
)

PRIVATE_DEPENDS(
    Ecs
    Scene
    Thread
)

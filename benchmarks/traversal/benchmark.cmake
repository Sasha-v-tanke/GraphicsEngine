BENCHMARK(Traversal)

SOURCES(
    acceptance.cpp
    adaptive.cpp
    transforms.cpp
    query.cpp
    workload.cpp
    workload.h
    workload_metrics.cpp
    workload_metrics.h
)

PRIVATE_DEPENDS(
    Ecs
    Scene
    Thread
)

BENCHMARK(MainExecutor)

SOURCES(
    priority.cpp
    benchmark_main.cpp
    dyld_observer.cpp
)

PRIVATE_DEPENDS(Application Thread)

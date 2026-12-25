TEST_SUITE(Renderer)

SOURCES(
    standard_graph.cpp
    recording_plan.cpp
    incremental_extraction.cpp
    resource_readiness.cpp
    execution_validation.cpp
    light_components.cpp
    model.cpp
    render_graph.cpp
    render_world.cpp
)

PRIVATE_DEPENDS(
    Renderer
    Ecs
    Engine
    Math
    Resources
    Thread
)

TEST_LABELS(
    small
    cpp
    renderer
)

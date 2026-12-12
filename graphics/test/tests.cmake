TEST_SUITE(Graphics)

TEST(Graphics)

SOURCES(
    readback.cpp
    submission_uses.cpp
    graphics.cpp
)

PRIVATE_DEPENDS(
    Graphics
    Resources
)

TEST_LABELS(
    small
    cpp
    graphics
)

RECURSE(retirement_fault)

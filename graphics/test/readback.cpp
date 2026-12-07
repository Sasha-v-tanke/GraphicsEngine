#include <algorithm>
#include <array>
#include <barrier>
#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>

#include <graphics/backend/readback_state.h>
#include <graphics/readback.h>
#include <gtest/gtest.h>

namespace {

TEST(ReadbackOperation, FailureNeverPublishesAndReleaseOnlyDropsOneHandle) {
    const auto state = std::make_shared<NGraphics::NBackend::ReadbackState>();
    NGraphics::ReadbackOperation operation = state->MakeOperation();
    const NGraphics::ReadbackOperation copy = operation;
    EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::PENDING);
    EXPECT_TRUE(operation.GetBytes().empty());
    const std::exception_ptr failure = std::make_exception_ptr(std::runtime_error("invalidate failed"));
    state->Fail(NGraphics::EReadbackStatus::FAILED, failure);
    operation.Release();
    EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::INVALID);
    EXPECT_FALSE(operation.Cancel());
    EXPECT_EQ(copy.GetStatus(), NGraphics::EReadbackStatus::FAILED);
    EXPECT_EQ(copy.GetFailure(), failure);
    EXPECT_TRUE(copy.GetBytes().empty());
    EXPECT_FALSE(copy.Cancel());
}

TEST(ReadbackOperation, CancellationRacesWithWholeResultPublication) {
    constexpr std::array expected{std::byte{0x12}, std::byte{0x34}, std::byte{0x56}};
    for (int iteration = 0; iteration < 64; ++iteration) {
        const auto state = std::make_shared<NGraphics::NBackend::ReadbackState>();
        const NGraphics::ReadbackOperation operation = state->MakeOperation();
        std::barrier start{2};
        std::jthread observer([operation, &start, &expected] {
            start.arrive_and_wait();
            if (operation.Cancel()) {
                EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::CANCELLED);
                EXPECT_TRUE(operation.GetBytes().empty());
            } else {
                EXPECT_EQ(operation.GetStatus(), NGraphics::EReadbackStatus::READY);
                EXPECT_TRUE(std::ranges::equal(operation.GetBytes(), expected));
            }
        });
        start.arrive_and_wait();
        state->Publish({expected.begin(), expected.end()});
    }
}

} // namespace

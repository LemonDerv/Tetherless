#include <gtest/gtest.h>

#include <chrono>

#include "core/timer.hpp"

namespace tetherless::core {
namespace {

TEST(TimerTest, NeverDividesByZeroOrStallsOnZeroDt) {
    // Regression test for Bug #4 (1.0f / dt and signed rdtsc() negative wrap in FUN_180083a20)
    using namespace std::chrono_literals;
    const auto t0 = PeriodicTimer::Clock::now();

    PeriodicTimer timer(100ms, 300ms, 12345ULL);
    EXPECT_FALSE(timer.tick(t0));
    // Repeated zero-dt frames (e.g. loading screen / pause) must never falsely trigger
    for (int i = 0; i < 100; ++i) {
        EXPECT_FALSE(timer.tick(t0));
    }

    const auto interval = timer.current_interval();
    EXPECT_GE(interval, 100ms);
    EXPECT_LE(interval, 300ms);

    EXPECT_FALSE(timer.tick(t0 + interval - 1ms));
    EXPECT_TRUE(timer.tick(t0 + interval));
}

}  // namespace
}  // namespace tetherless::core

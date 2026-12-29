/**
 * @file tests/unit/test_pointer_follow.cpp
 * @brief Test src/pointer_follow.h.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <optional>
#include <utility>

// local includes
#include <src/pointer_follow.h>

namespace {
  constexpr video::monitor_area_t small_monitor {0, 0, 1920, 1080};
  constexpr video::monitor_area_t large_monitor {1920, 0, 2560, 1440};
  using position_t = video::pointer_position_t;
}  // namespace

TEST(PointerFollowTest, KeepsRelativePositionAcrossMonitorSizes) {
  EXPECT_EQ(video::follow_monitor_switch({960, 540}, small_monitor, large_monitor), (position_t {1920 + 1280, 720}));
  EXPECT_EQ(video::follow_monitor_switch({1920 + 640, 1080}, large_monitor, small_monitor), (position_t {480, 810}));
}

TEST(PointerFollowTest, StaysInsideTheNewMonitorAtItsCorners) {
  for (const auto &[from, to] : {std::pair {small_monitor, large_monitor}, std::pair {large_monitor, small_monitor}}) {
    const auto first = video::follow_monitor_switch({from.x, from.y}, from, to);
    const auto last = video::follow_monitor_switch({from.x + from.width - 1, from.y + from.height - 1}, from, to);
    ASSERT_TRUE(first && last);
    EXPECT_TRUE(to.contains(first->x, first->y));
    EXPECT_TRUE(to.contains(last->x, last->y));
  }
}

TEST(PointerFollowTest, SwitchingThereAndBackReturnsToTheSamePlace) {
  for (int x = 0; x < small_monitor.width; ++x) {
    const position_t start {x, x % small_monitor.height};
    const auto there = video::follow_monitor_switch(start, small_monitor, large_monitor);
    ASSERT_TRUE(there);
    EXPECT_EQ(video::follow_monitor_switch(*there, large_monitor, small_monitor), start);
  }
}

TEST(PointerFollowTest, LeavesPointerAlreadyOnTheNewMonitor) {
  EXPECT_EQ(video::follow_monitor_switch({2000, 100}, small_monitor, large_monitor), std::nullopt);
  EXPECT_EQ(video::follow_monitor_switch({100, 100}, small_monitor, small_monitor), std::nullopt);
}

TEST(PointerFollowTest, BringsStrayPointerInFromTheNearestEdge) {
  constexpr video::monitor_area_t left_monitor {-1920, 0, 1920, 1080};
  EXPECT_EQ(video::follow_monitor_switch({5000, 540}, small_monitor, left_monitor), (position_t {-1, 540}));
}

TEST(PointerFollowTest, IgnoresEmptyAreas) {
  EXPECT_EQ(video::follow_monitor_switch({10, 10}, {}, large_monitor), std::nullopt);
  EXPECT_EQ(video::follow_monitor_switch({10, 10}, small_monitor, {}), std::nullopt);
}

/**
 * @file tests/unit/test_video_pacing.cpp
 * @brief moonlight-fixed: tests for the video pacing math (src/video_pacing.h).
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>

// local includes
#include <src/video_pacing.h>

using namespace std::chrono_literals;

TEST(VideoPacingTests, SustainedRateUsesHeadroomUnlessMeasuredIsHigher) {
  EXPECT_EQ(video_pacing::rate_bps(0, 50000), 40'000'000u);  // 80 % of 50 Mbps
  EXPECT_EQ(video_pacing::rate_bps(30000, 50000), 40'000'000u);  // own lower output doesn't ratchet down
  EXPECT_EQ(video_pacing::rate_bps(65000, 50000), 65'000'000u);  // measured above budget wins
  EXPECT_EQ(video_pacing::rate_bps(0, 0), 0u);
}

TEST(VideoPacingTests, FrameFitsHalfTheFrameInterval) {
  const auto interval = video_pacing::frame_interval(60.0);
  // 1 MB at 40 Mbps would take 200 ms; it must fit in half of 16.7 ms instead
  const auto rate = video_pacing::frame_rate_bps(40'000'000, 1'000'000, interval);
  const auto duration = video_pacing::packet_slot(1, 1'000'000, rate);
  EXPECT_LE(duration, interval / 2 + 1us);
  EXPECT_GE(duration, interval / 2 - 1us);
  // A small frame keeps the sustained rate
  EXPECT_EQ(video_pacing::frame_rate_bps(40'000'000, 10'000, interval), 40'000'000u);
  EXPECT_EQ(video_pacing::frame_rate_bps(40'000'000, 10'000, 0ns), 0u);
}

TEST(VideoPacingTests, PacketSlots) {
  EXPECT_EQ(video_pacing::packet_slot(0, 1400, 8'000'000), 0ns);
  EXPECT_EQ(video_pacing::packet_slot(1000, 1000, 8'000'000), 1s);  // 1 MB at 8 Mbps
  EXPECT_EQ(video_pacing::packet_slot(10, 1000, 0), 0ns);
}

TEST(VideoPacingTests, NoPacingWhileAFrameWaitsOrBelowThreshold) {
  const auto now = std::chrono::steady_clock::now();
  video_pacing::pacer_t pacer {now};
  const auto interval = video_pacing::frame_interval(60.0);
  EXPECT_FALSE(pacer.begin_frame(now, true, true, 40'000'000, 200'000, interval).paced);
  EXPECT_FALSE(pacer.begin_frame(now, false, false, 40'000'000, 200'000, interval).paced);
  EXPECT_TRUE(pacer.begin_frame(now, false, true, 40'000'000, 200'000, interval).paced);
  EXPECT_FALSE(video_pacing::should_pace(65535, 65536));
  EXPECT_TRUE(video_pacing::should_pace(65536, 65536));
  EXPECT_FALSE(video_pacing::should_pace(1 << 20, 0));
}

TEST(VideoPacingTests, ScheduleNeverReachesPastOneFrameInterval) {
  const auto now = std::chrono::steady_clock::now();
  video_pacing::pacer_t pacer {now};
  const auto interval = video_pacing::frame_interval(60.0);
  auto frame = pacer.begin_frame(now, false, true, 40'000'000, 200'000, interval);
  // Pretend far more was sent than planned
  pacer.end_frame(frame, 100'000, 1400, now);
  EXPECT_EQ(pacer.next_frame_start(), frame.start + interval);
}

TEST(VideoPacingTests, MeasuredBitrateWindow) {
  video_pacing::measured_bitrate_t meter;
  EXPECT_EQ(meter.kbps(10'000), 0);
  meter.add_bytes(250'000, 10'000);  // 2 Mbit inside a 2 s window
  EXPECT_EQ(meter.kbps(10'050), 1000);
  EXPECT_EQ(meter.kbps(12'500), 0);  // out of the window
}

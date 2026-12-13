/**
 * @file src/video_pacing.h
 * @brief moonlight-fixed: rate selection and packet time slots for large video frames.
 *
 * Ported from Foundation Sunshine (src/streaming/video_pacing.h and src/streaming/measured_bitrate.h,
 * GPL-3.0, https://github.com/qiin2333/foundation-sunshine), trimmed to what the video send thread uses.
 *
 * Pacing exists to keep one frame from leaving as a single line-rate burst, which overflows the
 * small queues of Wi-Fi access points and shows up as lost packets on the client (RFC 8085 3.1.6).
 * It must never become a queue of its own: the video thread sends frames one after another, so a
 * frame that takes longer to pace than the frame interval delays every frame behind it. So:
 *  - only frames of at least `video_pacing_threshold` bytes are paced;
 *  - the rate is max(80 % of the encoder bitrate, the measured send rate), raised further so that
 *    one frame takes at most 50 % of the frame interval;
 *  - a frame is not paced at all while another frame is already queued behind it.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace video_pacing {

  /// Sustained pacing rate as a share of the configured encoder bitrate.
  constexpr std::uint64_t headroom_percent = 80;

  /// A paced frame is spread over at most this share of the frame interval, whatever its size.
  constexpr std::uint64_t frame_share_percent = 50;

  /**
   * @brief The sustained pacing rate: what a frame of ordinary size is paced at.
   *
   * A measurement above the encoder budget is a lower bound on the path, so it is used as the path
   * rate. A lower measurement is this process's own recent output and pacing from it would ratchet
   * down, so then pace at the configured rate with headroom.
   *
   * @param measured_kbps Measured send rate over the last two seconds (0 if unknown).
   * @param configured_kbps Encoder bitrate in effect.
   * @return Rate in bits per second, 0 when nothing is known.
   */
  inline std::uint64_t rate_bps(int measured_kbps, int configured_kbps) noexcept {
    if (measured_kbps > configured_kbps && measured_kbps > 0) {
      return static_cast<std::uint64_t>(measured_kbps) * 1000;
    }
    if (configured_kbps <= 0) {
      return 0;
    }
    return static_cast<std::uint64_t>(configured_kbps) * 1000 * headroom_percent / 100;
  }

  /**
   * @brief The rate one frame is paced at: the sustained rate, raised so the frame fits its share of the frame interval.
   *
   * @param sustained_bps The rate from rate_bps().
   * @param wire_bytes The bytes this frame puts on the wire, parity included.
   * @param frame_interval The capture interval of the stream.
   * @return 0 when the frame cannot be paced (no sustained rate or no interval).
   */
  inline std::uint64_t frame_rate_bps(std::uint64_t sustained_bps, std::size_t wire_bytes, std::chrono::nanoseconds frame_interval) noexcept {
    if (sustained_bps == 0 || frame_interval.count() <= 0) {
      return 0;
    }
    const long double budget_seconds = static_cast<long double>(frame_interval.count()) * 1e-9L *
                                       static_cast<long double>(frame_share_percent) / 100.0L;
    const auto needed = static_cast<long double>(wire_bytes) * 8.0L / budget_seconds;
    return std::max(sustained_bps, static_cast<std::uint64_t>(needed + 0.5L));
  }

  /**
   * @brief The capture interval of a stream at the given frame rate.
   *
   * @param frames_per_second Stream frame rate.
   * @return Zero when the rate is unusable, which disables pacing.
   */
  inline std::chrono::nanoseconds frame_interval(double frames_per_second) noexcept {
    if (!(frames_per_second > 0.0)) {
      return {};
    }
    const double interval_ns = 1e9 / frames_per_second;
    if (!(interval_ns < 9.0e18)) {
      return {};
    }
    return std::chrono::nanoseconds {static_cast<std::int64_t>(interval_ns)};
  }

  /**
   * @brief Whether a frame is large enough to be paced.
   *
   * @param frame_bytes Encoded frame size.
   * @param threshold_bytes Configured threshold; 0 disables pacing.
   * @return True when the frame should be paced.
   */
  inline bool should_pace(std::size_t frame_bytes, std::size_t threshold_bytes) noexcept {
    return threshold_bytes != 0 && frame_bytes >= threshold_bytes;
  }

  /**
   * @brief Elapsed time at which packet number `packet_index` may be submitted at `rate_bps`.
   *
   * floor(packet_index * packet_bytes * 8e9 / rate_bps) nanoseconds, in integers while the product
   * fits in 64 bits (every frame a stream sends), saturating instead of wrapping.
   *
   * @param packet_index Packets already submitted in this frame.
   * @param packet_bytes Bytes per packet.
   * @param rate_bps Pacing rate.
   * @return Offset from the start of the frame.
   */
  inline std::chrono::nanoseconds packet_slot(std::size_t packet_index, std::size_t packet_bytes, std::uint64_t rate_bps) noexcept {
    if (rate_bps == 0 || packet_bytes == 0 || packet_index == 0) {
      return {};
    }
    constexpr std::uint64_t ns_per_byte_second = 8ull * 1'000'000'000ull;
    constexpr auto max_ns = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (static_cast<std::uint64_t>(packet_index) <= std::numeric_limits<std::uint64_t>::max() / ns_per_byte_second / packet_bytes) {
      const auto ns = static_cast<std::uint64_t>(packet_index) * packet_bytes * ns_per_byte_second / rate_bps;
      return std::chrono::nanoseconds {static_cast<std::int64_t>(std::min(ns, max_ns))};
    }
    const double ns = static_cast<double>(packet_index) * static_cast<double>(packet_bytes) * 8e9 / static_cast<double>(rate_bps);
    return std::chrono::nanoseconds {ns >= 9.2e18 ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(ns)};
  }

  /**
   * @brief The schedule of the video send thread: where each paced frame starts and when each batch is due.
   *
   * A waiting frame means the thread is already late, and pacing would only make it later, so that
   * frame goes out at once. The schedule a frame leaves is never later than one frame interval after
   * it began, so it cannot reach into the next capture.
   */
  class pacer_t {
  public:
    using clock = std::chrono::steady_clock;

    /**
     * @brief Pacing decision for one frame.
     */
    struct frame_t {
      bool paced = false;  ///< Whether batches of this frame wait for their slot.
      clock::time_point start {};  ///< Time slot zero of the frame.
      std::uint64_t rate_bps = 0;  ///< Rate the frame is paced at.
      std::chrono::nanoseconds interval {};  ///< Frame interval of the stream.
    };

    /**
     * @brief Start the schedule.
     *
     * @param now Current time.
     */
    explicit pacer_t(clock::time_point now = clock::now()):
        next_frame_start_ {now} {
    }

    /**
     * @brief Decide how a frame is sent.
     *
     * @param now Current time.
     * @param frame_waiting Another frame is already queued behind this one.
     * @param large_enough The frame passed should_pace().
     * @param sustained_bps Rate from rate_bps().
     * @param wire_bytes Bytes the frame puts on the wire, parity included.
     * @param frame_interval Capture interval of the stream.
     * @return The pacing decision.
     */
    frame_t begin_frame(clock::time_point now, bool frame_waiting, bool large_enough, std::uint64_t sustained_bps, std::size_t wire_bytes, std::chrono::nanoseconds frame_interval) const noexcept {
      frame_t frame;
      frame.start = now;
      frame.interval = frame_interval;
      frame.rate_bps = frame_rate_bps(sustained_bps, wire_bytes, frame_interval);
      frame.paced = large_enough && !frame_waiting && frame.rate_bps != 0;
      if (frame.paced) {
        frame.start = std::max(next_frame_start_, now);
      }
      return frame;
    }

    /**
     * @brief The time a batch may go out.
     *
     * @param frame Decision from begin_frame().
     * @param packets_sent Packets of this frame already submitted.
     * @param packet_bytes Bytes per packet.
     * @return Due time.
     */
    [[nodiscard]] clock::time_point due(const frame_t &frame, std::size_t packets_sent, std::size_t packet_bytes) const noexcept {
      return frame.start + packet_slot(packets_sent, packet_bytes, frame.rate_bps);
    }

    /**
     * @brief Record where the frame's schedule ended, for the next frame.
     *
     * @param frame Decision from begin_frame().
     * @param packets_sent Packets of this frame submitted.
     * @param packet_bytes Bytes per packet.
     * @param now Current time.
     */
    void end_frame(const frame_t &frame, std::size_t packets_sent, std::size_t packet_bytes, clock::time_point now) noexcept {
      if (!frame.paced) {
        next_frame_start_ = now;
        return;
      }
      next_frame_start_ = std::min(frame.start + packet_slot(packets_sent, packet_bytes, frame.rate_bps), frame.start + frame.interval);
    }

    /**
     * @brief Where the next paced frame may start.
     *
     * @return Time point.
     */
    [[nodiscard]] clock::time_point next_frame_start() const noexcept {
      return next_frame_start_;
    }

  private:
    clock::time_point next_frame_start_;
  };

  /**
   * @brief Sliding two-second window over bytes handed to the socket by one thread.
   *
   * 20 buckets of 100 ms; a reader sums the buckets still inside the window and divides by the whole
   * window, so no recent sample gives 0, never a stale rate.
   */
  class measured_bitrate_t {
  public:
    static constexpr std::uint64_t bucket_ms = 100;  ///< Width of one bucket.
    static constexpr std::uint64_t window_ms = 2000;  ///< Width of the window.
    static constexpr std::size_t bucket_count = window_ms / bucket_ms;  ///< Buckets in the window.

    /**
     * @brief Count bytes sent now.
     *
     * @param bytes Bytes sent.
     * @param now_ms Monotonic time in milliseconds.
     */
    void add_bytes(std::uint64_t bytes, std::uint64_t now_ms) noexcept {
      const auto epoch = now_ms / bucket_ms;
      auto &bucket = buckets_[epoch % bucket_count];
      if (bucket.epoch != epoch) {
        bucket = {epoch, 0};
      }
      bucket.bytes += bytes;
    }

    /**
     * @brief Kilobits per second over the whole window.
     *
     * @param now_ms Monotonic time in milliseconds.
     * @return 0 when nothing was counted inside the window.
     */
    [[nodiscard]] int kbps(std::uint64_t now_ms) const noexcept {
      const auto now_epoch = now_ms / bucket_ms;
      std::uint64_t total = 0;
      for (const auto &bucket : buckets_) {
        if (bucket.bytes != 0 && bucket.epoch <= now_epoch && now_epoch - bucket.epoch < bucket_count) {
          total += bucket.bytes;
        }
      }
      const auto rate = total * 8 / window_ms;
      return static_cast<int>(std::min<std::uint64_t>(rate, std::numeric_limits<int>::max()));
    }

  private:
    struct bucket_t {
      std::uint64_t epoch = 0;
      std::uint64_t bytes = 0;
    };

    std::array<bucket_t, bucket_count> buckets_ {};
  };

}  // namespace video_pacing

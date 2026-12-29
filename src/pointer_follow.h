/**
 * @file src/pointer_follow.h
 * @brief Work out where the mouse pointer goes when the streamed monitor is switched.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstdint>
#include <optional>

namespace video {
  /**
   * @brief Desktop area covered by one monitor, in physical pixels.
   */
  struct monitor_area_t {
    int x = 0;  ///< Left edge.
    int y = 0;  ///< Top edge.
    int width = 0;  ///< Width.
    int height = 0;  ///< Height.

    /**
     * @brief Check whether a desktop position is on this monitor.
     *
     * @param px Horizontal desktop position.
     * @param py Vertical desktop position.
     * @return True when the position is inside the area.
     */
    [[nodiscard]] constexpr bool contains(int px, int py) const {
      return px >= x && py >= y && px < x + width && py < y + height;
    }
  };

  /**
   * @brief Desktop position of the mouse pointer.
   */
  struct pointer_position_t {
    int x = 0;  ///< Horizontal position.
    int y = 0;  ///< Vertical position.

    bool operator==(const pointer_position_t &) const = default;
  };

  /**
   * @brief Map the pointer to the same relative position on the newly streamed monitor.
   * @details Relative, because the monitors may differ in size: the client shows either one filling its window.
   * A pointer that had strayed off the old monitor is brought in from that monitor's nearest edge.
   *
   * @param pointer Current pointer position.
   * @param from Monitor streamed before the switch.
   * @param to Monitor streamed after the switch.
   * @return New position, or `std::nullopt` when the pointer is already on the new monitor or an area is empty.
   */
  constexpr std::optional<pointer_position_t> follow_monitor_switch(const pointer_position_t &pointer, const monitor_area_t &from, const monitor_area_t &to) {
    if (from.width <= 0 || from.height <= 0 || to.width <= 0 || to.height <= 0 || to.contains(pointer.x, pointer.y)) {
      return std::nullopt;
    }

    // Scale the centers of pixels, so that switching there and back returns to the same place
    const auto scale = [](int position, int from_start, int from_size, int to_start, int to_size) {
      const std::int64_t local = std::clamp(position - from_start, 0, from_size - 1);
      return to_start + static_cast<int>((2 * local + 1) * to_size / (2 * static_cast<std::int64_t>(from_size)));
    };
    return pointer_position_t {
      scale(pointer.x, from.x, from.width, to.x, to.width),
      scale(pointer.y, from.y, from.height, to.y, to.height),
    };
  }
}  // namespace video

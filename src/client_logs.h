/**
 * @file src/client_logs.h
 * @brief Declarations for the moonlight-fixed client log receiver and status heartbeat.
 *
 * moonlight-fixed clients stream their log over TCP to the host they have paired with, so
 * connection problems seen on a laptop can be read on the host. Each client process gets one
 * file under `<appdata>/client_logs/<client name>/`, appended to if the client reconnects.
 *
 * The same thread writes `<appdata>/fixed_status.json` every few seconds (pid, version,
 * active sessions, time). The updater uses it to avoid restarting Sunshine mid-stream and to
 * notice a Sunshine that has stopped responding.
 */
#pragma once

#include <cstdint>

namespace client_logs {
  constexpr std::uint16_t DEFAULT_PORT = 48100;  ///< TCP port the receiver listens on.

  /**
   * @brief Run the receiver and the heartbeat until shutdown is requested.
   */
  void start();
}  // namespace client_logs

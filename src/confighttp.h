/**
 * @file src/confighttp.h
 * @brief Declarations for the headless LinkPulse loopback HTTP + Bearer IPC control server.
 */
#pragma once

namespace confighttp {
  constexpr auto PORT_HTTPS = 1;  ///< Legacy offset constant kept for compatibility with shared helpers.

  /**
   * @brief Start the loopback-only HTTP control server on 127.0.0.1:0 with Bearer token auth.
   *
   * Requires a hardened token delivered via stdin (`LINKPULSE_CORE_TOKEN=<hex>\n`) or an
   * owner-only `0600` file (`LINKPULSE_CORE_TOKEN_FILE`). Prints and flushes a single-line JSON
   * handshake `LINKPULSE_CORE_READY {...}` to stdout immediately after binding and listening.
   */
  void start();
}  // namespace confighttp

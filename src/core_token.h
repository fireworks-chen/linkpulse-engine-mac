/**
 * @file src/core_token.h
 * @brief Hardened loopback Bearer token resolution for LinkPulse headless macOS engine.
 *
 * Accepts the per-process control token exclusively via:
 *   1. Piped `stdin` handshake line: `LINKPULSE_CORE_TOKEN=<token>\n`
 *   2. Ephemeral owner-only (`0600`) file referenced by `LINKPULSE_CORE_TOKEN_FILE`
 *
 * Legacy `LINKPULSE_CORE_TOKEN` environment-variable transport is permanently rejected and
 * actively scrubbed from the process environment (`unsetenv`) to prevent secret disclosure via
 * `ps eww` / `KERN_PROCARGS2`.
 */
#pragma once

#include <string>
#include <string_view>

namespace core_token {
  constexpr std::size_t MIN_TOKEN_LEN = 32;
  constexpr std::size_t MAX_TOKEN_LEN = 1024;
  constexpr std::string_view STDIN_PREFIX = "LINKPULSE_CORE_TOKEN=";

  enum class transport_e {
    none,
    stdin_pipe,
    token_file,
  };

  struct result_t {
    std::string token;
    transport_e transport {transport_e::none};
    bool stdin_keepalive_available {false};
    std::string error;

    [[nodiscard]] bool ok() const noexcept {
      return !token.empty() && transport != transport_e::none;
    }
  };

  /**
   * @brief Machine-readable transport label exposed on `/internal/health`.
   */
  std::string_view transport_name(transport_e transport) noexcept;

  /**
   * @brief Pure/testable token resolver accepting explicit fd and environment values.
   */
  result_t resolve_from_inputs(
    int stdin_fd,
    const char *token_file_path,
    const char *legacy_env_token,
    int stdin_timeout_ms = -1
  );

  /**
   * @brief Resolve and cache the process-wide core token once during startup.
   *
   * Also scrubs any stray `LINKPULSE_CORE_TOKEN` from the process environment.
   */
  const result_t &init();

  /**
   * @brief Access the cached process-wide token (invokes `init()` if not yet initialized).
   */
  const result_t &cached();
}  // namespace core_token

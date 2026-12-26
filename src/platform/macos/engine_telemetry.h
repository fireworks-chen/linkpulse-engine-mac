/**
 * @file src/platform/macos/engine_telemetry.h
 * @brief Lightweight atomic telemetry shared between macOS capture backends and internal health IPC.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace platf::macos_telemetry {
  enum class video_state_e : int {
    idle = 0,
    running = 1,
    reinit = 2,
    error = 3,
  };

  enum class audio_state_e : int {
    idle = 0,
    running = 1,
    unavailable_muted = 2,
  };

  inline std::atomic<int> video_state {static_cast<int>(video_state_e::idle)};
  inline std::atomic<int> audio_state {static_cast<int>(audio_state_e::idle)};
  inline std::atomic<bool> audio_degraded {false};
  inline std::atomic<std::int64_t> last_sc_error_code {0};

  inline void set_video_state(video_state_e state) noexcept {
    video_state.store(static_cast<int>(state), std::memory_order_relaxed);
  }

  inline std::string_view video_state_name() noexcept {
    switch (static_cast<video_state_e>(video_state.load(std::memory_order_relaxed))) {
      case video_state_e::running:
        return "running";
      case video_state_e::reinit:
        return "reinit";
      case video_state_e::error:
        return "error";
      case video_state_e::idle:
      default:
        return "idle";
    }
  }

  inline void set_audio_state(audio_state_e state, bool degraded) noexcept {
    audio_state.store(static_cast<int>(state), std::memory_order_relaxed);
    audio_degraded.store(degraded, std::memory_order_relaxed);
  }

  inline std::string_view audio_state_name() noexcept {
    switch (static_cast<audio_state_e>(audio_state.load(std::memory_order_relaxed))) {
      case audio_state_e::running:
        return "running";
      case audio_state_e::unavailable_muted:
        return "unavailable_muted";
      case audio_state_e::idle:
      default:
        return "idle";
    }
  }

  inline void record_sc_error(std::int64_t code) noexcept {
    last_sc_error_code.store(code, std::memory_order_relaxed);
  }

  inline void clear_sc_error() noexcept {
    last_sc_error_code.store(0, std::memory_order_relaxed);
  }
}  // namespace platf::macos_telemetry

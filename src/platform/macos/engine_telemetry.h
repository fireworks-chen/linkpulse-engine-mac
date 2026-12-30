/**
 * @file src/platform/macos/engine_telemetry.h
 * @brief Lightweight atomic telemetry shared between macOS capture backends and internal health IPC.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

#ifdef LINKPULSE_MAC_FPS_TELEMETRY
  #include <boost/log/sources/record_ostream.hpp>
  #include <boost/log/sources/severity_logger.hpp>

  #include "src/logging.h"
#endif

#ifndef LINKPULSE_ENGINE_GIT_REV
  #define LINKPULSE_ENGINE_GIT_REV "unknown"
#endif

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

  // Always-on lightweight atomic streaming metrics exposed via GET /internal/health.
  inline std::atomic<std::uint64_t> vt_drop_count {0};
  inline std::atomic<std::uint64_t> enobufs_drop_count {0};
  inline std::atomic<std::uint64_t> capture_age_us_ewma {0};
  inline std::atomic<std::uint64_t> encode_us_ewma {0};
  inline std::atomic<std::uint64_t> pacer_us_ewma {0};

  inline std::atomic<std::int64_t> fps_window_start_ns {0};
  inline std::atomic<std::uint64_t> fps_window_capture_frames {0};
  inline std::atomic<std::uint64_t> fps_window_duplicate_frames {0};
  inline std::atomic<std::uint64_t> last_capture_fps_x100 {0};
  inline std::atomic<std::uint64_t> last_duplicate_fps_x100 {0};

  inline constexpr std::string_view engine_git_rev() noexcept {
    return LINKPULSE_ENGINE_GIT_REV;
  }

  inline void update_ewma_us(std::atomic<std::uint64_t> &target, std::uint64_t sample_us) noexcept {
    auto current = target.load(std::memory_order_relaxed);
    while (true) {
      const auto next = (current == 0) ? sample_us : ((current * 7ULL + sample_us) / 8ULL);
      if (target.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
        return;
      }
    }
  }

  inline void maybe_roll_fps_window(std::int64_t now_ns) noexcept {
    auto prev_ns = fps_window_start_ns.load(std::memory_order_relaxed);
    if (prev_ns == 0) {
      fps_window_start_ns.compare_exchange_strong(prev_ns, now_ns, std::memory_order_relaxed);
      return;
    }
    constexpr std::int64_t window_ns = 1'000'000'000LL;
    const auto elapsed_ns = now_ns - prev_ns;
    if (elapsed_ns < window_ns) {
      return;
    }
    if (!fps_window_start_ns.compare_exchange_strong(prev_ns, now_ns, std::memory_order_acq_rel)) {
      return;
    }
    const auto cap = fps_window_capture_frames.exchange(0, std::memory_order_relaxed);
    const auto dup = fps_window_duplicate_frames.exchange(0, std::memory_order_relaxed);
    // If idle > 3s, report 0 rather than stale rate from a previous burst.
    if (elapsed_ns > 3'000'000'000LL) {
      last_capture_fps_x100.store(0, std::memory_order_relaxed);
      last_duplicate_fps_x100.store(0, std::memory_order_relaxed);
      return;
    }
    const auto cap_x100 = static_cast<std::uint64_t>(
      (static_cast<double>(cap) * 1e11) / static_cast<double>(elapsed_ns)
    );
    const auto dup_x100 = static_cast<std::uint64_t>(
      (static_cast<double>(dup) * 1e11) / static_cast<double>(elapsed_ns)
    );
    last_capture_fps_x100.store(cap_x100, std::memory_order_relaxed);
    last_duplicate_fps_x100.store(dup_x100, std::memory_order_relaxed);
  }

  inline void record_frame_output(bool captured_new_frame) noexcept {
    if (captured_new_frame) {
      fps_window_capture_frames.fetch_add(1, std::memory_order_relaxed);
    } else {
      fps_window_duplicate_frames.fetch_add(1, std::memory_order_relaxed);
    }
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()
    )
                          .count();
    maybe_roll_fps_window(now_ns);
  }

  inline void record_capture_age_us(std::uint64_t age_us) noexcept {
    update_ewma_us(capture_age_us_ewma, age_us);
  }

  inline void record_encode_duration_us(std::uint64_t encode_us) noexcept {
    update_ewma_us(encode_us_ewma, encode_us);
  }

  inline void record_pacer_duration_us(std::uint64_t pacer_us) noexcept {
    update_ewma_us(pacer_us_ewma, pacer_us);
  }

  inline void record_vt_drop() noexcept {
    vt_drop_count.fetch_add(1, std::memory_order_relaxed);
  }

  inline void record_enobufs_drop(std::uint64_t count = 1) noexcept {
    enobufs_drop_count.fetch_add(count, std::memory_order_relaxed);
  }

  inline void reset_stream_metrics() noexcept {
    fps_window_start_ns.store(0, std::memory_order_relaxed);
    fps_window_capture_frames.store(0, std::memory_order_relaxed);
    fps_window_duplicate_frames.store(0, std::memory_order_relaxed);
    last_capture_fps_x100.store(0, std::memory_order_relaxed);
    last_duplicate_fps_x100.store(0, std::memory_order_relaxed);
    capture_age_us_ewma.store(0, std::memory_order_relaxed);
    encode_us_ewma.store(0, std::memory_order_relaxed);
    pacer_us_ewma.store(0, std::memory_order_relaxed);
  }

  struct health_metrics_snapshot_t {
    double capture_fps = 0.0;
    double duplicate_fps = 0.0;
    std::uint64_t vt_drops = 0;
    std::uint64_t enobufs_drops = 0;
    double capture_age_ms = 0.0;
    double encode_ms = 0.0;
    double pacer_ms = 0.0;
  };

  inline health_metrics_snapshot_t snapshot_health_metrics() noexcept {
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()
    )
                          .count();
    maybe_roll_fps_window(now_ns);
    return health_metrics_snapshot_t {
      static_cast<double>(last_capture_fps_x100.load(std::memory_order_relaxed)) / 100.0,
      static_cast<double>(last_duplicate_fps_x100.load(std::memory_order_relaxed)) / 100.0,
      vt_drop_count.load(std::memory_order_relaxed),
      enobufs_drop_count.load(std::memory_order_relaxed),
      static_cast<double>(capture_age_us_ewma.load(std::memory_order_relaxed)) / 1000.0,
      static_cast<double>(encode_us_ewma.load(std::memory_order_relaxed)) / 1000.0,
      static_cast<double>(pacer_us_ewma.load(std::memory_order_relaxed)) / 1000.0,
    };
  }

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

#ifdef LINKPULSE_MAC_FPS_TELEMETRY
  /**
   * @brief Opt-in compile-time gated FPS/capture/encode diagnostic counters.
   *
   * Compiled out completely in default release builds; enable with `-DLINKPULSE_MAC_FPS_TELEMETRY`
   * to log 2-second summaries of SCK arrivals/overwrites, capture pool high-water marks,
   * real vs duplicate frame submissions, and VideoToolbox drops/rebuilds.
   */
  namespace fps {
    inline std::atomic<std::uint64_t> sck_frames_arrived {0};
    inline std::atomic<std::uint64_t> sck_frames_overwritten {0};
    inline std::atomic<std::uint64_t> pool_allocated_hwm {0};
    inline std::atomic<std::uint64_t> pool_in_use_hwm {0};
    inline std::atomic<std::uint64_t> encode_frames_real {0};
    inline std::atomic<std::uint64_t> encode_frames_duplicate {0};
    inline std::atomic<std::uint64_t> encode_session_starts {0};
    inline std::atomic<std::uint64_t> encode_session_restarts {0};
    inline std::atomic<std::uint64_t> vt_submit_drops {0};
    inline std::atomic<std::uint64_t> vt_callback_drops {0};
    inline std::atomic<std::uint64_t> vt_session_inits {0};
    inline std::atomic<std::int64_t> last_report_ns {0};
    // Dedicated multithreaded Boost.Log logger so telemetry never contends with non-_mt global loggers.
    inline boost::log::sources::severity_logger_mt<int> telemetry_logger;

    inline void update_max(std::atomic<std::uint64_t> &target, std::uint64_t value) noexcept {
      auto current = target.load(std::memory_order_relaxed);
      while (current < value && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
      }
    }

    inline void record_sck_arrival(bool overwrote_unconsumed) noexcept {
      sck_frames_arrived.fetch_add(1, std::memory_order_relaxed);
      if (overwrote_unconsumed) {
        sck_frames_overwritten.fetch_add(1, std::memory_order_relaxed);
      }
    }

    inline void record_pool_usage(std::size_t allocated_count, std::size_t used_count) noexcept {
      update_max(pool_allocated_hwm, static_cast<std::uint64_t>(allocated_count));
      update_max(pool_in_use_hwm, static_cast<std::uint64_t>(used_count));
    }

    inline void record_encoded_frame(bool captured_new_frame) noexcept {
      if (captured_new_frame) {
        encode_frames_real.fetch_add(1, std::memory_order_relaxed);
      } else {
        encode_frames_duplicate.fetch_add(1, std::memory_order_relaxed);
      }
    }

    inline void record_encode_session_start(bool is_restart) noexcept {
      if (is_restart) {
        encode_session_restarts.fetch_add(1, std::memory_order_relaxed);
      } else {
        encode_session_starts.fetch_add(1, std::memory_order_relaxed);
      }
    }

    inline void record_vt_submit_drop() noexcept {
      vt_submit_drops.fetch_add(1, std::memory_order_relaxed);
    }

    inline void record_vt_callback_drop() noexcept {
      vt_callback_drops.fetch_add(1, std::memory_order_relaxed);
    }

    inline void record_vt_session_init() noexcept {
      vt_session_inits.fetch_add(1, std::memory_order_relaxed);
    }

    inline void maybe_log_summary() {
      const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()
      )
                            .count();
      auto prev_ns = last_report_ns.load(std::memory_order_relaxed);
      if (prev_ns == 0) {
        last_report_ns.compare_exchange_strong(prev_ns, now_ns, std::memory_order_relaxed);
        return;
      }
      constexpr std::int64_t report_interval_ns = 2'000'000'000LL;
      if (now_ns - prev_ns < report_interval_ns) {
        return;
      }
      if (!last_report_ns.compare_exchange_strong(prev_ns, now_ns, std::memory_order_acq_rel)) {
        return;
      }

      const double elapsed_s = static_cast<double>(now_ns - prev_ns) / 1e9;
      const auto sck_in = sck_frames_arrived.exchange(0, std::memory_order_relaxed);
      const auto sck_ow = sck_frames_overwritten.exchange(0, std::memory_order_relaxed);
      const auto alloc_hwm = pool_allocated_hwm.exchange(0, std::memory_order_relaxed);
      const auto used_hwm = pool_in_use_hwm.exchange(0, std::memory_order_relaxed);
      const auto enc_real = encode_frames_real.exchange(0, std::memory_order_relaxed);
      const auto enc_dup = encode_frames_duplicate.exchange(0, std::memory_order_relaxed);
      const auto enc_starts = encode_session_starts.exchange(0, std::memory_order_relaxed);
      const auto enc_restarts = encode_session_restarts.exchange(0, std::memory_order_relaxed);
      const auto vt_sub_drops = vt_submit_drops.exchange(0, std::memory_order_relaxed);
      const auto vt_cb_drops = vt_callback_drops.exchange(0, std::memory_order_relaxed);
      const auto vt_inits = vt_session_inits.exchange(0, std::memory_order_relaxed);

      // Severity 2 matches logging.cpp's `info` level.
      BOOST_LOG_SEV(telemetry_logger, 2)
        << "MacFPS[" << elapsed_s << "s]: sck_in=" << sck_in
        << " sck_overwrite=" << sck_ow
        << " pool_alloc_hwm=" << alloc_hwm
        << " pool_used_hwm=" << used_hwm
        << " enc_real=" << enc_real
        << " enc_dup=" << enc_dup
        << " enc_starts=" << enc_starts
        << " enc_restarts=" << enc_restarts
        << " vt_submit_drops=" << vt_sub_drops
        << " vt_cb_drops=" << vt_cb_drops
        << " vt_inits=" << vt_inits;
    }
  }  // namespace fps
#endif
}  // namespace platf::macos_telemetry

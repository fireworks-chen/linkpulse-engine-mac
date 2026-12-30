/**
 * @file src/platform/macos/power_activity.h
 * @brief RAII NSProcessInfo latency-critical activity assertion for active macOS streaming.
 */
#pragma once

namespace platf::macos {
  /**
   * @brief Scoped `NSActivityLatencyCritical | NSActivityUserInitiatedAllowingIdleSystemSleep` guard.
   *
   * Held strictly while at least one streaming session is active so macOS does not apply App Nap,
   * Efficiency-core demotion, or aggressive timer coalescing to the headless engine during active
   * streaming, while releasing cleanly when idle to preserve battery life.
   */
  class scoped_power_activity_t {
  public:
    explicit scoped_power_activity_t(const char *reason = "LinkPulse active remote stream");
    ~scoped_power_activity_t();

    scoped_power_activity_t(const scoped_power_activity_t &) = delete;
    scoped_power_activity_t &operator=(const scoped_power_activity_t &) = delete;

    scoped_power_activity_t(scoped_power_activity_t &&other) noexcept;
    scoped_power_activity_t &operator=(scoped_power_activity_t &&other) noexcept;

    [[nodiscard]] bool active() const noexcept;

  private:
    void reset() noexcept;

    void *token_ {nullptr};  ///< Retained `id<NSObject>` token returned by `NSProcessInfo`.
  };
}  // namespace platf::macos

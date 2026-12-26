/**
 * @file src/platform/macos/parent_watchdog.h
 * @brief kqueue(EVFILT_PROC, NOTE_EXIT) parent-death watchdog for macOS headless engine.
 */
#pragma once

#include <memory>

#include "src/platform/common.h"
#include "src/thread_safe.h"

namespace platf::macos {
  /**
   * @brief Start watching the parent process (or LINKPULSE_PARENT_PID) via kqueue NOTE_EXIT.
   *
   * When the parent process exits or is killed, active streaming sessions, ScreenCaptureKit
   * streams, Core Audio taps, and display power assertions are torn down and the engine exits
   * within 200 ms.
   *
   * @param shutdown_event Process-wide shutdown event raised when parent exits.
   * @return RAII guard stopping the watchdog thread on normal shutdown, or nullptr if disabled.
   */
  std::unique_ptr<platf::deinit_t> start_parent_watchdog(std::shared_ptr<safe::event_t<bool>> shutdown_event);
}  // namespace platf::macos

/**
 * @file src/platform/macos/parent_watchdog.cpp
 * @brief kqueue(EVFILT_PROC, NOTE_EXIT) parent-death watchdog implementation.
 */
#include "src/platform/macos/parent_watchdog.h"

// standard includes
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

// platform includes
#include <csignal>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

// local includes
#include "src/core_token.h"
#include "src/display_device.h"
#include "src/logging.h"
#include "src/process.h"
#include "src/rtsp.h"

using namespace std::literals;

namespace platf::macos {
  namespace {
    struct watchdog_target_t {
      pid_t pid {0};
      bool explicit_env {false};
    };

    watchdog_target_t resolve_target_pid() {
      if (const char *env_pid = std::getenv("LINKPULSE_PARENT_PID"); env_pid != nullptr && env_pid[0] != '\0') {
        std::string_view sv {env_pid};
        if (sv == "0"sv || sv == "none"sv) {
          return {0, true};
        }
        pid_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
        if (ec == std::errc {} && ptr == sv.data() + sv.size() && parsed > 1) {
          return {parsed, true};
        }
      }
      return {getppid(), false};
    }

    bool parent_already_dead(pid_t target_pid, bool explicit_env) {
      if (!explicit_env && getppid() != target_pid) {
        return true;
      }
      return kill(target_pid, 0) < 0 && errno == ESRCH;
    }

    void trigger_parent_exit_self_destruct(pid_t target_pid, const std::shared_ptr<safe::event_t<bool>> &shutdown_event) {
      BOOST_LOG(info) << "Parent process (pid="sv << target_pid << ") exited; releasing streams and self-destructing within 200ms"sv;

      // Guarantee termination within <= 200 ms even if a teardown thread stalls.
      std::thread([]() {
        std::this_thread::sleep_for(150ms);
        logging::log_flush();
        _exit(0);
      }).detach();

      rtsp_stream::terminate_sessions();
      if (proc::proc.running() > 0) {
        proc::proc.terminate();
      }
      display_device::revert_configuration();

      if (shutdown_event) {
        shutdown_event->raise(true);
      }
    }

    class parent_watchdog_guard_t final: public platf::deinit_t {
    public:
      parent_watchdog_guard_t(pid_t target_pid, bool explicit_env, std::shared_ptr<safe::event_t<bool>> shutdown_event):
          _kq(kqueue()),
          _thread([this, target_pid, explicit_env, shutdown_event = std::move(shutdown_event)](std::stop_token stop) {
            platf::set_thread_name("parent_watchdog");
            run(stop, target_pid, explicit_env, shutdown_event);
          }) {
      }

      ~parent_watchdog_guard_t() override {
        _thread.request_stop();
        if (_thread.joinable()) {
          _thread.join();
        }
        if (_kq >= 0) {
          close(_kq);
          _kq = -1;
        }
      }

    private:
      void run(const std::stop_token &stop, pid_t target_pid, bool explicit_env, const std::shared_ptr<safe::event_t<bool>> &shutdown_event) {
        if (_kq < 0) {
          BOOST_LOG(warning) << "parent_watchdog: kqueue() failed ("sv << std::strerror(errno) << "); falling back to poll"sv;
          while (!stop.stop_requested()) {
            if (parent_already_dead(target_pid, explicit_env)) {
              trigger_parent_exit_self_destruct(target_pid, shutdown_event);
              return;
            }
            std::this_thread::sleep_for(50ms);
          }
          return;
        }

        struct kevent reg {};
        EV_SET(&reg, static_cast<uintptr_t>(target_pid), EVFILT_PROC, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_EXIT, 0, nullptr);

        if (kevent(_kq, &reg, 1, nullptr, 0, nullptr) < 0) {
          if (errno == ESRCH || parent_already_dead(target_pid, explicit_env)) {
            trigger_parent_exit_self_destruct(target_pid, shutdown_event);
            return;
          }
          BOOST_LOG(warning) << "parent_watchdog: kevent(EVFILT_PROC) registration failed for pid="sv << target_pid << ": "sv << std::strerror(errno);
        }

        const bool watch_stdin_eof = explicit_env && core_token::cached().stdin_keepalive_available;
        if (watch_stdin_eof) {
          struct kevent stdin_reg {};
          EV_SET(&stdin_reg, static_cast<uintptr_t>(STDIN_FILENO), EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
          if (kevent(_kq, &stdin_reg, 1, nullptr, 0, nullptr) < 0) {
            BOOST_LOG(warning) << "parent_watchdog: kevent(EVFILT_READ, stdin) registration failed: "sv << std::strerror(errno);
          }
        }

        // Close the TOCTOU window where parent exited before EV_ADD completed.
        if (parent_already_dead(target_pid, explicit_env)) {
          trigger_parent_exit_self_destruct(target_pid, shutdown_event);
          return;
        }

        BOOST_LOG(info) << "Parent watchdog armed via kqueue(EVFILT_PROC, NOTE_EXIT"sv
                        << (watch_stdin_eof ? " + stdin EOF keepalive"sv : ""sv)
                        << ") for pid="sv << target_pid;

        while (!stop.stop_requested()) {
          struct kevent ev {};
          struct timespec timeout {};
          timeout.tv_sec = 0;
          timeout.tv_nsec = 50 * 1000 * 1000;  // 50 ms wake interval for clean shutdown checks

          const int nev = kevent(_kq, nullptr, 0, &ev, 1, &timeout);
          if (nev > 0) {
            if (ev.filter == EVFILT_PROC && (ev.fflags & NOTE_EXIT)) {
              trigger_parent_exit_self_destruct(target_pid, shutdown_event);
              return;
            }
            if (watch_stdin_eof && ev.filter == EVFILT_READ) {
              if (shutdown_event && shutdown_event->peek()) {
                return;
              }
              if (ev.data > 0) {
                char drain[256];
                const auto to_read = std::min<std::size_t>(sizeof(drain), static_cast<std::size_t>(ev.data));
                const ssize_t n = read(STDIN_FILENO, drain, to_read);
                if (n == 0) {
                  trigger_parent_exit_self_destruct(target_pid, shutdown_event);
                  return;
                }
              }
              if ((ev.flags & EV_EOF) != 0) {
                trigger_parent_exit_self_destruct(target_pid, shutdown_event);
                return;
              }
            }
          }
          if (nev < 0 && errno != EINTR) {
            BOOST_LOG(warning) << "parent_watchdog: kevent wait failed: "sv << std::strerror(errno);
          }
          if (parent_already_dead(target_pid, explicit_env)) {
            trigger_parent_exit_self_destruct(target_pid, shutdown_event);
            return;
          }
        }
      }

      int _kq {-1};
      std::jthread _thread;
    };
  }  // namespace

  std::unique_ptr<platf::deinit_t> start_parent_watchdog(std::shared_ptr<safe::event_t<bool>> shutdown_event) {
    const auto target = resolve_target_pid();
    if (target.pid <= 1) {
      BOOST_LOG(debug) << "Parent watchdog inactive (parent pid="sv << target.pid << ")"sv;
      return nullptr;
    }
    return std::make_unique<parent_watchdog_guard_t>(target.pid, target.explicit_env, std::move(shutdown_event));
  }
}  // namespace platf::macos

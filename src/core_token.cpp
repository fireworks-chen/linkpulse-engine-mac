/**
 * @file src/core_token.cpp
 * @brief Hardened stdin-pipe + 0600 credential-file Bearer token loader.
 */
#include "core_token.h"

// standard includes
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

// platform includes
#ifndef _WIN32
  #include <fcntl.h>
  #include <poll.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

using namespace std::literals;

namespace core_token {
  namespace {
    constexpr std::size_t MAX_INPUT_BYTES = 4096;
    constexpr int STDIN_TIMEOUT_WITH_FILE_MS = 500;
    constexpr int STDIN_TIMEOUT_ONLY_MS = 1500;

    void secure_wipe(std::string &buf) {
      if (!buf.empty()) {
        volatile char *p = buf.data();
        for (std::size_t i = 0; i < buf.size(); ++i) {
          p[i] = '\0';
        }
        buf.clear();
      }
    }

    std::string_view trim_ascii(std::string_view sv) noexcept {
      auto is_ws = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
      };
      while (!sv.empty() && is_ws(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
      }
      while (!sv.empty() && is_ws(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
      }
      return sv;
    }

    bool is_valid_token(std::string_view token) noexcept {
      if (token.size() < MIN_TOKEN_LEN || token.size() > MAX_TOKEN_LEN) {
        return false;
      }
      for (const char ch : token) {
        const auto u = static_cast<unsigned char>(ch);
        if (u < 0x21 || u > 0x7e) {
          return false;
        }
      }
      return true;
    }

    std::string_view extract_token(std::string_view raw, bool require_prefix) noexcept {
      const auto trimmed = trim_ascii(raw);
      if (trimmed.starts_with(STDIN_PREFIX)) {
        return trim_ascii(trimmed.substr(STDIN_PREFIX.size()));
      }
      if (require_prefix) {
        return {};
      }
      return trimmed;
    }

#ifndef _WIN32
    enum class stdin_read_status_e {
      unavailable,
      timeout,
      eof_empty,
      got_line,
      error,
    };

    stdin_read_status_e read_stdin_line(
      int fd,
      int timeout_ms,
      std::string &out_line,
      bool &out_saw_eof,
      bool &out_is_stream_pipe
    ) {
      out_line.clear();
      out_saw_eof = false;
      out_is_stream_pipe = false;

      if (fd < 0 || ::isatty(fd) != 0) {
        return stdin_read_status_e::unavailable;
      }

      struct stat st {};
      if (::fstat(fd, &st) != 0) {
        return stdin_read_status_e::unavailable;
      }

      const bool is_fifo_or_sock = S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode);
      const bool is_reg = S_ISREG(st.st_mode);
      if (!is_fifo_or_sock && !is_reg) {
        // Skip character devices such as /dev/null immediately without blocking.
        return stdin_read_status_e::unavailable;
      }
      out_is_stream_pipe = is_fifo_or_sock;

      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      bool got_newline = false;

      while (out_line.size() < MAX_INPUT_BYTES) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining <= 0) {
          return out_line.empty() ? stdin_read_status_e::timeout : stdin_read_status_e::got_line;
        }

        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        const int poll_rc = ::poll(&pfd, 1, static_cast<int>(remaining));
        if (poll_rc < 0) {
          if (errno == EINTR) {
            continue;
          }
          return stdin_read_status_e::error;
        }
        if (poll_rc == 0) {
          return out_line.empty() ? stdin_read_status_e::timeout : stdin_read_status_e::got_line;
        }

        if ((pfd.revents & POLLNVAL) != 0) {
          return stdin_read_status_e::unavailable;
        }

        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
          char ch = 0;
          const ssize_t n = ::read(fd, &ch, 1);
          if (n < 0) {
            if (errno == EINTR) {
              continue;
            }
            return stdin_read_status_e::error;
          }
          if (n == 0) {
            out_saw_eof = true;
            break;
          }
          if (ch == '\n') {
            got_newline = true;
            break;
          }
          out_line.push_back(ch);
        }
      }

      if (got_newline || !out_line.empty()) {
        return stdin_read_status_e::got_line;
      }
      return out_saw_eof ? stdin_read_status_e::eof_empty : stdin_read_status_e::timeout;
    }

    bool read_secure_token_file(const char *path, std::string &out_token, std::string &out_error) {
      out_token.clear();
      out_error.clear();

      if (path == nullptr || path[0] == '\0') {
        out_error = "LINKPULSE_CORE_TOKEN_FILE is empty";
        return false;
      }

      int open_flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
      open_flags |= O_NOFOLLOW;
#endif
      const int fd = ::open(path, open_flags);
      if (fd < 0) {
        if (errno == ELOOP) {
          out_error = "LINKPULSE_CORE_TOKEN_FILE must not be a symbolic link";
        } else {
          out_error = std::string {"failed to open LINKPULSE_CORE_TOKEN_FILE: "} + std::strerror(errno);
        }
        return false;
      }

      struct stat st {};
      if (::fstat(fd, &st) != 0) {
        const int saved_errno = errno;
        ::close(fd);
        out_error = std::string {"failed to stat LINKPULSE_CORE_TOKEN_FILE: "} + std::strerror(saved_errno);
        return false;
      }

      if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        out_error = "LINKPULSE_CORE_TOKEN_FILE must be a regular file";
        return false;
      }

      if (st.st_uid != ::geteuid()) {
        ::close(fd);
        out_error = "LINKPULSE_CORE_TOKEN_FILE must be owned by the current effective user";
        return false;
      }

      if ((st.st_mode & 0077) != 0) {
        ::close(fd);
        out_error = "LINKPULSE_CORE_TOKEN_FILE permissions are too permissive (must be owner-only 0600)";
        return false;
      }

      if (st.st_size <= 0 || static_cast<std::size_t>(st.st_size) > MAX_INPUT_BYTES) {
        ::close(fd);
        out_error = "LINKPULSE_CORE_TOKEN_FILE has invalid size";
        return false;
      }

      std::string raw;
      raw.reserve(static_cast<std::size_t>(st.st_size));
      char buf[512];
      while (raw.size() <= MAX_INPUT_BYTES) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          const int saved_errno = errno;
          ::close(fd);
          std::memset(buf, 0, sizeof(buf));
          secure_wipe(raw);
          out_error = std::string {"failed to read LINKPULSE_CORE_TOKEN_FILE: "} + std::strerror(saved_errno);
          return false;
        }
        if (n == 0) {
          break;
        }
        raw.append(buf, static_cast<std::size_t>(n));
      }
      ::close(fd);
      std::memset(buf, 0, sizeof(buf));

      const auto candidate = extract_token(raw, false);
      if (!is_valid_token(candidate)) {
        secure_wipe(raw);
        out_error = "LINKPULSE_CORE_TOKEN_FILE does not contain a valid >=32-char token";
        return false;
      }

      out_token.assign(candidate.data(), candidate.size());
      secure_wipe(raw);
      return true;
    }
#endif
  }  // namespace

  std::string_view transport_name(transport_e transport) noexcept {
    switch (transport) {
      case transport_e::stdin_pipe:
        return "stdin"sv;
      case transport_e::token_file:
        return "token_file"sv;
      case transport_e::none:
      default:
        return "none"sv;
    }
  }

  result_t resolve_from_inputs(
    int stdin_fd,
    const char *token_file_path,
    const char *legacy_env_token,
    int stdin_timeout_ms
  ) {
    result_t res;
    const bool has_token_file = token_file_path != nullptr && token_file_path[0] != '\0';
    const bool has_legacy_env = legacy_env_token != nullptr && legacy_env_token[0] != '\0';

#ifndef _WIN32
    // Priority 1: Hardened stdin pipe line (`LINKPULSE_CORE_TOKEN=<hex>\n`).
    const int effective_timeout_ms =
      stdin_timeout_ms >= 0 ? stdin_timeout_ms : (has_token_file ? STDIN_TIMEOUT_WITH_FILE_MS : STDIN_TIMEOUT_ONLY_MS);

    std::string stdin_line;
    bool saw_eof = false;
    bool is_stream_pipe = false;
    std::string stdin_err;
    const auto stdin_status = read_stdin_line(stdin_fd, effective_timeout_ms, stdin_line, saw_eof, is_stream_pipe);
    if (stdin_status == stdin_read_status_e::got_line) {
      const auto candidate = extract_token(stdin_line, true);
      if (is_valid_token(candidate)) {
        res.token.assign(candidate.data(), candidate.size());
        res.transport = transport_e::stdin_pipe;
        res.stdin_keepalive_available = is_stream_pipe && !saw_eof;
        secure_wipe(stdin_line);
        return res;
      }
      stdin_err = "stdin line did not match LINKPULSE_CORE_TOKEN=<32+-char-token>";
      secure_wipe(stdin_line);
    } else {
      secure_wipe(stdin_line);
    }

    // Priority 2: Hardened ephemeral owner-only (0600) credential file (`LINKPULSE_CORE_TOKEN_FILE`).
    std::string file_err;
    if (has_token_file) {
      std::string file_token;
      if (read_secure_token_file(token_file_path, file_token, file_err)) {
        res.token = std::move(file_token);
        res.transport = transport_e::token_file;
        res.stdin_keepalive_available = false;
        return res;
      }
    }

    // Legacy LINKPULSE_CORE_TOKEN environment variable fallback is permanently disabled.
    if (!file_err.empty()) {
      res.error = file_err;
    } else if (!stdin_err.empty()) {
      res.error = stdin_err;
    } else if (has_legacy_env) {
      res.error =
        "LINKPULSE_CORE_TOKEN environment variable transport is permanently disabled; "
        "provide the token via stdin (`LINKPULSE_CORE_TOKEN=<token>\\n`) or an owner-only 0600 LINKPULSE_CORE_TOKEN_FILE";
    } else {
      res.error =
        "Missing hardened core token: provide `LINKPULSE_CORE_TOKEN=<token>\\n` on stdin or set an owner-only 0600 LINKPULSE_CORE_TOKEN_FILE";
    }
#else
    (void) stdin_fd;
    (void) token_file_path;
    (void) legacy_env_token;
    (void) stdin_timeout_ms;
    (void) has_token_file;
    (void) has_legacy_env;
    res.error = "core_token hardened POSIX transport is unsupported on this platform";
#endif

    return res;
  }

  const result_t &init() {
    static std::mutex init_mutex;
    static bool initialized = false;
    static result_t cached_result;

    std::lock_guard lock {init_mutex};
    if (!initialized) {
      const char *token_file_env = std::getenv("LINKPULSE_CORE_TOKEN_FILE");
      const char *legacy_env = std::getenv("LINKPULSE_CORE_TOKEN");
      cached_result = resolve_from_inputs(
#ifndef _WIN32
        STDIN_FILENO,
#else
        -1,
#endif
        token_file_env,
        legacy_env
      );
#ifndef _WIN32
      // Scrub any legacy env token from the process environment immediately.
      ::unsetenv("LINKPULSE_CORE_TOKEN");
#endif
      initialized = true;
    }
    return cached_result;
  }

  const result_t &cached() {
    return init();
  }
}  // namespace core_token

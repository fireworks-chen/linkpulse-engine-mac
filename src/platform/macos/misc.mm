/**
 * @file src/platform/macos/misc.mm
 * @brief Miscellaneous definitions for macOS platform.
 */

// Required for IPV6_PKTINFO with Darwin headers
#ifndef __APPLE_USE_RFC_3542  // NOLINT(bugprone-reserved-identifier)
  /**
   * @def __APPLE_USE_RFC_3542
   * @brief Macro for APPLE USE RFC 3542.
   */
  #define __APPLE_USE_RFC_3542 1
#endif

// standard includes
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

// platform includes
#include <AppKit/AppKit.h>
#include <arpa/inet.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <Foundation/Foundation.h>
#include <ifaddrs.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <net/if_dl.h>
#include <poll.h>
#include <pwd.h>
#include <sys/qos.h>
#include <sys/socket.h>

// lib includes
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/host_name.hpp>

// local includes
#include "misc.h"
#include "src/compat/boost_process.h"
#include "src/config.h"
#include "src/entry_handler.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/macos/engine_telemetry.h"

using namespace std::literals;
namespace fs = std::filesystem;
namespace bp = boost::process::v1;

namespace platf {

// Even though the following two functions are available starting in macOS 10.15, they weren't
// actually in the Mac SDK until Xcode 12.2, the first to include the SDK for macOS 11
#if __MAC_OS_X_VERSION_MAX_ALLOWED < 110000  // __MAC_11_0
  // If they're not in the SDK then we can use our own function definitions.
  // Need to use weak import so that this will link in macOS 10.14 and earlier
  /**
   * @brief Query macOS screen-capture permission without prompting the user.
   *
   * @return True when screen-capture permission is granted.
   */
  extern "C" bool CGPreflightScreenCaptureAccess(void) __attribute__((weak_import));
  /**
   * @brief Request macOS screen-capture permission from the user.
   *
   * @return True when screen-capture permission is granted.
   */
  extern "C" bool CGRequestScreenCaptureAccess(void) __attribute__((weak_import));
#endif

  namespace {
    /**
     * @brief Check screen recording without showing a macOS prompt.
     *
     * @return True when capture is allowed.
     */
    bool screen_recording_granted() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#pragma clang diagnostic ignored "-Wtautological-pointer-compare"
      return CGPreflightScreenCaptureAccess != nullptr && CGPreflightScreenCaptureAccess();
#pragma clang diagnostic pop
    }
  }  // namespace

  permission_request_action_t permission_request_action(bool /*granted*/, int /*previous_state*/, bool /*startup*/, bool /*retry_manual_request*/) {
    return permission_request_action_t::none;
  }

  bool supports_local_network_privacy(int major_version) {
    return major_version >= 15;
  }

  bool should_request_startup_system_audio_permission(bool /*has_custom_sink*/, bool /*previously_requested*/) {
    return false;
  }

  std::vector<permission_status_t> get_permission_statuses() {
    const auto screen_granted = screen_recording_granted();
    const auto input_granted = CGPreflightPostEventAccess();

    std::vector<permission_status_t> statuses {
      {"screen_recording", screen_granted ? "granted" : "denied", true, true, false},
      {"input", input_granted ? "granted" : "denied", config::input.keyboard || config::input.mouse, true, false},
      {"system_audio", "on_use", true, false, false},
      {"local_network", "on_use", true, false, false},
    };
    return statuses;
  }

  bool should_request_startup_permission(const permission_status_t & /*permission*/, bool /*notifications_enabled*/) {
    return false;
  }

  bool request_permission(std::string_view /*id*/) {
    // Headless engine never invokes interactive TCC/Settings prompts; LinkPulse host app handles UX.
    return false;
  }

  void request_startup_permissions(bool /*notifications_enabled*/) {
    // Intentionally disabled in headless LinkPulse engine.
  }

  void request_startup_system_audio_permission() {
    // Intentionally disabled in headless LinkPulse engine.
  }

  bool is_screen_capture_allowed() {
    return screen_recording_granted();
  }

  bool is_accessibility_allowed() {
    return CGPreflightPostEventAccess();
  }

  std::unique_ptr<deinit_t> init() {
    // Never block control-plane startup or trigger TCC dialogs when permissions are not yet granted.
    if (!screen_recording_granted()) {
      BOOST_LOG(warning) << "Screen Recording permission is not currently granted; control plane will stay active in degraded/standby mode."sv;
    }
    if (!CGPreflightPostEventAccess()) {
      BOOST_LOG(warning) << "Accessibility (PostEvent) permission is not currently granted; input injection will remain unavailable until granted."sv;
    }
    return std::make_unique<deinit_t>();
  }

  fs::path appdata() {
    if (const char *override_dir = std::getenv("LINKPULSE_ENGINE_DATA_DIR"); override_dir != nullptr && override_dir[0] != '\0') {
      return fs::path {override_dir};
    }

    const char *homedir = std::getenv("HOME");
    if (homedir == nullptr || homedir[0] == '\0') {
      if (const auto *pw = getpwuid(geteuid()); pw != nullptr && pw->pw_dir != nullptr) {
        homedir = pw->pw_dir;
      } else {
        homedir = "/tmp";
      }
    }

    return fs::path {homedir} / "Library/Application Support/io.linkpulse.desktop/host"sv;
  }

  /**
   * @brief XDG Portal token path (unused on MacOS).
   *
   * @return Path of portal_token in appdata path.
   */
  std::filesystem::path get_xdg_restore_token_path() {
    return appdata() / "portal_token";
  }

  using ifaddr_t = util::safe_ptr<ifaddrs, freeifaddrs>;

  ifaddr_t get_ifaddrs() {
    ifaddrs *p {nullptr};

    getifaddrs(&p);

    return ifaddr_t {p};
  }

  std::string from_sockaddr(const sockaddr *const ip_addr) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
    }

    return std::string {data};
  }

  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const ip_addr) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    std::uint16_t port = 0;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
      port = ((sockaddr_in6 *) ip_addr)->sin6_port;
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
      port = ((sockaddr_in *) ip_addr)->sin_port;
    }

    return {port, std::string {data}};
  }

  std::string get_mac_address(const std::string_view &address) {
    auto ifaddrs = get_ifaddrs();

    for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
      if (pos->ifa_addr && address == from_sockaddr(pos->ifa_addr)) {
        BOOST_LOG(verbose) << "Looking for MAC of "sv << pos->ifa_name;

        struct ifaddrs *ifap, *ifaptr;
        unsigned char *ptr;
        std::string mac_address;

        if (getifaddrs(&ifap) == 0) {
          for (ifaptr = ifap; ifaptr != nullptr; ifaptr = (ifaptr)->ifa_next) {
            if (!strcmp((ifaptr)->ifa_name, pos->ifa_name) && (((ifaptr)->ifa_addr)->sa_family == AF_LINK)) {
              ptr = (unsigned char *) LLADDR((struct sockaddr_dl *) (ifaptr)->ifa_addr);
              char buff[100];

              snprintf(buff, sizeof(buff), "%02x:%02x:%02x:%02x:%02x:%02x", *ptr, *(ptr + 1), *(ptr + 2), *(ptr + 3), *(ptr + 4), *(ptr + 5));
              mac_address = buff;
              break;
            }
          }

          freeifaddrs(ifap);

          if (ifaptr != nullptr) {
            BOOST_LOG(verbose) << "Found MAC of "sv << pos->ifa_name << ": "sv << mac_address;
            return mac_address;
          }
        }
      }
    }

    BOOST_LOG(warning) << "Unable to find MAC address for "sv << address;
    return "00:00:00:00:00:00"s;
  }

  bp::child run_command(const std::string &cmd, const boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, const launch_options_t &options) {
    const auto group = options.group;
    // clang-format off
    if (!group) {
      if (!file) {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > bp::null, bp::std_err > bp::null, bp::limit_handles, ec);
      }
      else {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > file, bp::std_err > file, bp::limit_handles, ec);
      }
    }
    else {
      if (!file) {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > bp::null, bp::std_err > bp::null, bp::limit_handles, ec, *group);
      }
      else {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > file, bp::std_err > file, bp::limit_handles, ec, *group);
      }
    }
    // clang-format on
  }

  void open_url(const std::string &url) {
    BOOST_LOG(debug) << "Headless LinkPulse engine ignored open_url("sv << url << ")"sv;
  }

  void adjust_thread_priority(thread_priority_e priority) {
    qos_class_t mac_priority;

    switch (priority) {
      case thread_priority_e::low:
        mac_priority = QOS_CLASS_UTILITY;
        break;
      case thread_priority_e::normal:
        mac_priority = QOS_CLASS_DEFAULT;
        break;
      case thread_priority_e::high:
        mac_priority = QOS_CLASS_USER_INITIATED;
        break;
      case thread_priority_e::critical:
        mac_priority = QOS_CLASS_USER_INTERACTIVE;
        break;
      default:
        BOOST_LOG(error) << "Unknown thread priority: "sv << (int) priority;
        return;
    }

    // https://github.com/apple/darwin-libpthread/blob/main/include/sys/qos.h
    pthread_set_qos_class_self_np(mac_priority, 0);
  }

  void set_thread_name(std::string_view name) {
    std::string thread_name {name};
    pthread_setname_np(thread_name.c_str());
  }

  void enable_mouse_keys() {
    // Unimplemented
  }

  void streaming_will_start() {
    // Nothing to do
  }

  void streaming_will_stop() {
    // Nothing to do
  }

  void restart() {
    // Headless LinkPulse engine never forks/execvs itself; exit cleanly so the enclosing host supervisor decides restart policy.
    BOOST_LOG(info) << "Restart requested; shutting down cleanly for supervisor."sv;
    lifetime::exit_sunshine(0, true);
  }

  bool request_process_group_exit(std::uintptr_t native_handle) {
    if (killpg((pid_t) native_handle, SIGTERM) == 0 || errno == ESRCH) {
      BOOST_LOG(debug) << "Successfully sent SIGTERM to process group: "sv << native_handle;
      return true;
    } else {
      BOOST_LOG(warning) << "Unable to send SIGTERM to process group ["sv << native_handle << "]: "sv << errno;
      return false;
    }
  }

  bool process_group_running(std::uintptr_t native_handle) {
    return waitpid(-((pid_t) native_handle), nullptr, WNOHANG) >= 0;
  }

  struct sockaddr_in to_sockaddr(boost::asio::ip::address_v4 address, uint16_t port) {
    struct sockaddr_in saddr_v4 = {};

    saddr_v4.sin_family = AF_INET;
    saddr_v4.sin_port = htons(port);

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v4.sin_addr, addr_bytes.data(), sizeof(saddr_v4.sin_addr));

    return saddr_v4;
  }

  struct sockaddr_in6 to_sockaddr(boost::asio::ip::address_v6 address, uint16_t port) {
    struct sockaddr_in6 saddr_v6 = {};

    saddr_v6.sin6_family = AF_INET6;
    saddr_v6.sin6_port = htons(port);
    saddr_v6.sin6_scope_id = address.scope_id();

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v6.sin6_addr, addr_bytes.data(), sizeof(saddr_v6.sin6_addr));

    return saddr_v6;
  }

  namespace {
    /**
     * @brief Sleep using `mach_wait_until` with overflow-safe 128-bit nanosecond conversion.
     *
     * Avoids userspace timer coalescing slack when combined with `NSActivityLatencyCritical`.
     */
    void mach_sleep_for(std::chrono::nanoseconds duration) noexcept {
      if (duration.count() <= 0) {
        return;
      }
      static const mach_timebase_info_data_t timebase = []() {
        mach_timebase_info_data_t info {};
        if (mach_timebase_info(&info) != KERN_SUCCESS || info.numer == 0 || info.denom == 0) {
          info.numer = 1;
          info.denom = 1;
        }
        return info;
      }();

      const auto ns = static_cast<std::uint64_t>(duration.count());
      const auto ticks = static_cast<std::uint64_t>(
        (static_cast<unsigned __int128>(ns) * timebase.denom) / timebase.numer
      );
      const std::uint64_t now = mach_absolute_time();
      const std::uint64_t deadline = (std::numeric_limits<std::uint64_t>::max() - now < ticks)
                                       ? std::numeric_limits<std::uint64_t>::max()
                                       : (now + ticks);
      mach_wait_until(deadline);
    }

    struct prepared_udp_msg_t {
      struct sockaddr_in taddr_v4 {};
      struct sockaddr_in6 taddr_v6 {};
      union {
        char buf[std::max(CMSG_SPACE(sizeof(struct in_pktinfo)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
        struct cmsghdr alignment;
      } cmbuf {};
      struct msghdr msg {};

      void init(
        const boost::asio::ip::address &target_address,
        uint16_t target_port,
        const boost::asio::ip::address &source_address
      ) {
        msg = {};
        if (target_address.is_v6()) {
          taddr_v6 = to_sockaddr(target_address.to_v6(), target_port);
          msg.msg_name = reinterpret_cast<struct sockaddr *>(&taddr_v6);
          msg.msg_namelen = sizeof(taddr_v6);
        } else {
          taddr_v4 = to_sockaddr(target_address.to_v4(), target_port);
          msg.msg_name = reinterpret_cast<struct sockaddr *>(&taddr_v4);
          msg.msg_namelen = sizeof(taddr_v4);
        }

        socklen_t cmbuflen = 0;
        msg.msg_control = cmbuf.buf;
        msg.msg_controllen = sizeof(cmbuf.buf);

        auto pktinfo_cm = CMSG_FIRSTHDR(&msg);
        if (source_address.is_v6()) {
          struct in6_pktinfo pktInfo {};
          struct sockaddr_in6 saddr_v6 = to_sockaddr(source_address.to_v6(), 0);
          pktInfo.ipi6_addr = saddr_v6.sin6_addr;
          pktInfo.ipi6_ifindex = 0;

          cmbuflen += CMSG_SPACE(sizeof(pktInfo));
          pktinfo_cm->cmsg_level = IPPROTO_IPV6;
          pktinfo_cm->cmsg_type = IPV6_PKTINFO;
          pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
          memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
        } else {
          struct in_pktinfo pktInfo {};
          struct sockaddr_in saddr_v4 = to_sockaddr(source_address.to_v4(), 0);
          pktInfo.ipi_spec_dst = saddr_v4.sin_addr;
          pktInfo.ipi_ifindex = 0;

          cmbuflen += CMSG_SPACE(sizeof(pktInfo));
          pktinfo_cm->cmsg_level = IPPROTO_IP;
          pktinfo_cm->cmsg_type = IP_PKTINFO;
          pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
          memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
        }

        msg.msg_controllen = cmbuflen;
      }
    };

    bool sendmsg_with_retry(
      int sockfd,
      struct msghdr &msg,
      std::chrono::nanoseconds &enobufs_budget_remaining,
      std::chrono::microseconds &backoff_us,
      bool &enobufs_exhausted
    ) {
      constexpr int kPollTimeoutMs = 5;
      constexpr int kMaxEagainPolls = 4;
      int eagain_polls = 0;

      while (true) {
        const ssize_t bytes_sent = sendmsg(sockfd, &msg, 0);
        if (bytes_sent >= 0) {
          backoff_us = std::chrono::microseconds {200};
          return true;
        }

        const int err = errno;
        if (err == EINTR) {
          continue;
        }

        if (err == EAGAIN || err == EWOULDBLOCK) {
          if (++eagain_polls > kMaxEagainPolls) {
            BOOST_LOG(warning) << "sendmsg() EAGAIN poll budget exceeded"sv;
            return false;
          }
          struct pollfd pfd {};
          pfd.fd = sockfd;
          pfd.events = POLLOUT;
          const int pr = poll(&pfd, 1, kPollTimeoutMs);
          if (pr == 1) {
            continue;
          }
          if (pr < 0 && errno == EINTR) {
            continue;
          }
          if (pr < 0) {
            BOOST_LOG(warning) << "poll() failed: "sv << errno;
          }
          return false;
        }

        if (err == ENOBUFS) {
          if (enobufs_budget_remaining <= std::chrono::nanoseconds::zero()) {
            enobufs_exhausted = true;
            return false;
          }
          const auto sleep_dur = std::min<std::chrono::nanoseconds>(backoff_us, enobufs_budget_remaining);
          const auto before = std::chrono::steady_clock::now();
          mach_sleep_for(sleep_dur);
          const auto actual = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - before
          );
          const auto spent = std::max(sleep_dur, actual);
          enobufs_budget_remaining = (spent >= enobufs_budget_remaining)
                                       ? std::chrono::nanoseconds::zero()
                                       : (enobufs_budget_remaining - spent);
          backoff_us = std::min(backoff_us * 2, std::chrono::microseconds {1600});
          continue;
        }

        BOOST_LOG(warning) << "sendmsg() failed: "sv << err;
        return false;
      }
    }

    struct qos_registry_t {
      std::mutex mutex;
      std::unordered_map<int, int> ref_counts;
    };

    qos_registry_t &qos_registry() {
      static qos_registry_t registry;
      return registry;
    }
  }  // namespace

  bool send_batch(const batched_send_info_t &send_info) {
    if (send_info.block_count == 0) {
      return true;
    }

    const int sockfd = static_cast<int>(send_info.native_socket);
    prepared_udp_msg_t prepared;
    prepared.init(send_info.target_address, send_info.target_port, send_info.source_address);

    std::chrono::nanoseconds default_budget {std::chrono::milliseconds {4}};
    auto &enobufs_budget = send_info.enobufs_budget_remaining ? *send_info.enobufs_budget_remaining : default_budget;
    std::chrono::microseconds backoff_us {200};
    bool enobufs_exhausted = false;

    struct iovec iovs[2] = {};
    for (size_t i = 0; i < send_info.block_count; ++i) {
      const size_t block_idx = send_info.block_offset + i;
      int iovlen = 0;
      if (send_info.headers && send_info.header_size > 0) {
        iovs[iovlen].iov_base = const_cast<char *>(send_info.headers + (block_idx * send_info.header_size));
        iovs[iovlen].iov_len = send_info.header_size;
        ++iovlen;
      }

      const auto payload_desc = send_info.buffer_for_payload_offset(
        static_cast<ptrdiff_t>(block_idx * send_info.payload_size)
      );
      if (!payload_desc.buffer || payload_desc.size < send_info.payload_size) {
        BOOST_LOG(warning) << "send_batch() encountered out-of-range payload offset"sv;
        break;
      }
      iovs[iovlen].iov_base = const_cast<char *>(payload_desc.buffer);
      iovs[iovlen].iov_len = send_info.payload_size;
      ++iovlen;

      prepared.msg.msg_iov = iovs;
      prepared.msg.msg_iovlen = iovlen;

      if (!sendmsg_with_retry(sockfd, prepared.msg, enobufs_budget, backoff_us, enobufs_exhausted)) {
        if (enobufs_exhausted) {
          const auto dropped = static_cast<std::uint64_t>(send_info.block_count - i);
          macos_telemetry::record_enobufs_drop(dropped);
          BOOST_LOG(warning) << "send_batch() ENOBUFS frame budget exhausted; dropped "sv << dropped << " shards"sv;
          // Return true so videoBroadcastThread does not re-send the dropped batch via unbatched fallback.
          return true;
        }
        // Stop remaining packets in this batch on fatal socket error without triggering double-send.
        return true;
      }
    }

    return true;
  }

  bool send(send_info_t &send_info) {
    const int sockfd = static_cast<int>(send_info.native_socket);
    prepared_udp_msg_t prepared;
    prepared.init(send_info.target_address, send_info.target_port, send_info.source_address);

    struct iovec iovs[2] = {};
    int iovlen = 0;
    if (send_info.header && send_info.header_size > 0) {
      iovs[iovlen].iov_base = const_cast<char *>(send_info.header);
      iovs[iovlen].iov_len = send_info.header_size;
      ++iovlen;
    }
    iovs[iovlen].iov_base = const_cast<char *>(send_info.payload);
    iovs[iovlen].iov_len = send_info.payload_size;
    ++iovlen;

    prepared.msg.msg_iov = iovs;
    prepared.msg.msg_iovlen = iovlen;

    std::chrono::nanoseconds default_budget {std::chrono::milliseconds {2}};
    auto &enobufs_budget = send_info.enobufs_budget_remaining ? *send_info.enobufs_budget_remaining : default_budget;
    std::chrono::microseconds backoff_us {200};
    bool enobufs_exhausted = false;
    if (!sendmsg_with_retry(sockfd, prepared.msg, enobufs_budget, backoff_us, enobufs_exhausted)) {
      if (enobufs_exhausted) {
        macos_telemetry::record_enobufs_drop(1);
      }
      return false;
    }

    return true;
  }

  /**
   * @brief Owns per-socket QoS state that is restored once the last session on that socket exits.
   */
  class qos_t: public deinit_t {
  public:
    /**
     * @brief Apply macOS socket QoS settings for scoped cleanup.
     *
     * @param sockfd Native socket descriptor whose options are updated.
     * @param options Request options or socket options to apply.
     */
    qos_t(int sockfd, std::vector<std::tuple<int, int, int>> options):
        sockfd(sockfd),
        options(std::move(options)) {
      auto &reg = qos_registry();
      std::lock_guard lg {reg.mutex};
      ++reg.ref_counts[sockfd];
    }

    virtual ~qos_t() {
      bool should_reset = false;
      {
        auto &reg = qos_registry();
        std::lock_guard lg {reg.mutex};
        if (auto it = reg.ref_counts.find(sockfd); it != reg.ref_counts.end()) {
          if (--it->second <= 0) {
            reg.ref_counts.erase(it);
            should_reset = true;
          }
        }
      }
      if (should_reset) {
        for (const auto &tuple : options) {
          auto reset_val = std::get<2>(tuple);
          if (setsockopt(sockfd, std::get<0>(tuple), std::get<1>(tuple), &reset_val, sizeof(reset_val)) < 0) {
            BOOST_LOG(warning) << "Failed to reset option: "sv << errno;
          }
        }
      }
    }

  private:
    int sockfd;
    std::vector<std::tuple<int, int, int>> options;
  };

  /**
   * @brief Enables QoS on the given socket for traffic to the specified destination.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging) {
    int sockfd = (int) native_socket;
    std::vector<std::tuple<int, int, int>> reset_options;

    // We can use SO_NET_SERVICE_TYPE to set link-layer prioritization without DSCP tagging
    int service_type = 0;
    switch (data_type) {
      case qos_data_type_e::video:
        service_type = NET_SERVICE_TYPE_VI;
        break;
      case qos_data_type_e::audio:
        service_type = NET_SERVICE_TYPE_VO;
        break;
      default:
        BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
        break;
    }

    if (service_type) {
      if (setsockopt(sockfd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &service_type, sizeof(service_type)) == 0) {
        // Reset SO_NET_SERVICE_TYPE to best-effort when QoS is disabled
        reset_options.emplace_back(std::make_tuple(SOL_SOCKET, SO_NET_SERVICE_TYPE, NET_SERVICE_TYPE_BE));
      } else {
        BOOST_LOG(error) << "Failed to set SO_NET_SERVICE_TYPE: "sv << errno;
      }
    }

    if (dscp_tagging) {
      int level;
      int option;
      if (address.is_v6()) {
        level = IPPROTO_IPV6;
        option = IPV6_TCLASS;
      } else {
        level = IPPROTO_IP;
        option = IP_TOS;
      }

      // The specific DSCP values here are chosen to be consistent with Windows,
      // except that we use CS6 instead of CS7 for audio traffic.
      int dscp = 0;
      switch (data_type) {
        case qos_data_type_e::video:
          dscp = 40;
          break;
        case qos_data_type_e::audio:
          dscp = 48;
          break;
        default:
          BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
          break;
      }

      if (dscp) {
        // Shift to put the DSCP value in the correct position in the TOS field
        dscp <<= 2;

        if (setsockopt(sockfd, level, option, &dscp, sizeof(dscp)) == 0) {
          // Reset TOS/TCLASS to 0 (Best Effort; macOS rejects -1 for IP_TOS with EINVAL).
          reset_options.emplace_back(std::make_tuple(level, option, 0));
        } else {
          BOOST_LOG(error) << "Failed to set TOS/TCLASS: "sv << errno;
        }
      }
    }

    return std::make_unique<qos_t>(sockfd, reset_options);
  }

  std::string get_host_name() {
    try {
      return boost::asio::ip::host_name();
    } catch (boost::system::system_error &err) {
      BOOST_LOG(error) << "Failed to get hostname: "sv << err.what();
      return "LinkPulse"s;
    }
  }

  /**
   * @brief macOS high-precision timer implementation backed by a worker thread.
   */
  class macos_high_precision_timer: public high_precision_timer {
  public:
    void sleep_for(const std::chrono::nanoseconds &duration) override {
      mach_sleep_for(duration);
    }

    /**
     * @brief Explicitly report that the thread-based timer is always available.
     *
     * @return True because sleeping needs no additional timer resource.
     */
    explicit operator bool() override {
      return true;
    }
  };

  std::unique_ptr<high_precision_timer> create_high_precision_timer() {
    return std::make_unique<macos_high_precision_timer>();
  }

  std::string resolve_render_device() {
    return {};
  }
}  // namespace platf

namespace dyn {
  void *handle(const std::vector<const char *> &libs) {
    void *handle;

    for (auto lib : libs) {
      handle = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
      if (handle) {
        return handle;
      }
    }

    std::stringstream ss;
    ss << "Couldn't find any of the following libraries: ["sv << libs.front();
    std::for_each(std::begin(libs) + 1, std::end(libs), [&](auto lib) {
      ss << ", "sv << lib;
    });

    ss << ']';

    BOOST_LOG(error) << ss.str();

    return nullptr;
  }

  int load(void *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict) {
    int err = 0;
    for (auto &func : funcs) {
      TUPLE_2D_REF(fn, name, func);

      *fn = (void (*)()) dlsym(handle, name);

      if (!*fn && strict) {
        BOOST_LOG(error) << "Couldn't find function: "sv << name;

        err = -1;
      }
    }

    return err;
  }
}  // namespace dyn

/**
 * @file src/confighttp.cpp
 * @brief Headless LinkPulse loopback HTTP + Bearer IPC control plane (127.0.0.1:0).
 *
 * All Web UI HTML/static routes, BasicAuth, CSRF, and browser redirects are removed.
 * Every endpoint requires `Authorization: Bearer <LINKPULSE_CORE_TOKEN>` over 127.0.0.1.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

// platform includes
#ifndef _WIN32
  #include <unistd.h>
#endif

// lib includes
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "config.h"
#include "confighttp.h"
#include "core_token.h"
#include "crypto.h"
#include "display_device.h"
#include "entry_handler.h"
#include "file_handler.h"
#include "globals.h"
#include "input.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#include "rtsp.h"
#ifdef __APPLE__
  #include "platform/macos/engine_telemetry.h"
  #include "platform/macos/misc.h"
#endif

using namespace std::literals;

namespace confighttp {
  namespace {
    using http_server_t = SimpleWeb::Server<SimpleWeb::HTTP>;
    using resp_t = std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
    using req_t = std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

    std::mutex &display_target_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    bool constant_time_equals(std::string_view a, std::string_view b) {
      if (a.size() != b.size()) {
        return false;
      }
      if (a.empty()) {
        return true;
      }
      return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
    }

    void send_json(const resp_t &response, SimpleWeb::StatusCode status, const nlohmann::json &body) {
      const SimpleWeb::CaseInsensitiveMultimap headers {
        {"Content-Type", "application/json"},
        {"Cache-Control", "no-store"},
      };
      response->close_connection_after_response = true;
      response->write(status, body.dump(), headers);
    }

    bool authorize(const resp_t &response, const req_t &request, const std::string &expected_token) {
      const auto remote_addr = net::normalize_address(request->remote_endpoint().address());
      if (!remote_addr.is_loopback()) {
        BOOST_LOG(warning) << "Rejected non-loopback control API request from "sv << remote_addr.to_string();
        send_json(response, SimpleWeb::StatusCode::client_error_forbidden, {{"ok", false}, {"error", "loopback_only"}});
        return false;
      }

      const auto auth_it = request->header.find("authorization");
      if (auth_it == request->header.end()) {
        send_json(response, SimpleWeb::StatusCode::client_error_unauthorized, {{"ok", false}, {"error", "unauthorized"}});
        return false;
      }

      constexpr std::string_view prefix = "Bearer "sv;
      const std::string_view header_val = auth_it->second;
      if (header_val.size() <= prefix.size() || !header_val.starts_with(prefix)) {
        send_json(response, SimpleWeb::StatusCode::client_error_unauthorized, {{"ok", false}, {"error", "unauthorized"}});
        return false;
      }

      const std::string_view supplied_token = header_val.substr(prefix.size());
      if (!constant_time_equals(supplied_token, expected_token)) {
        send_json(response, SimpleWeb::StatusCode::client_error_unauthorized, {{"ok", false}, {"error", "unauthorized"}});
        return false;
      }

      return true;
    }

    std::optional<nlohmann::json> parse_json_body(const req_t &request) {
      std::stringstream ss;
      ss << request->content.rdbuf();
      const auto raw = ss.str();
      if (raw.empty()) {
        return nlohmann::json::object();
      }
      try {
        return nlohmann::json::parse(raw);
      } catch (const nlohmann::json::exception &) {
        return std::nullopt;
      }
    }

    nlohmann::json enumerate_displays_json() {
      nlohmann::json displays = nlohmann::json::array();
      for (const auto &dev : display_device::enumerate_devices()) {
        displays.push_back({
          {"display_id", dev.m_display_name},
          {"friendly_name", dev.m_friendly_name},
          {"device_id", dev.m_device_id},
          {"active", static_cast<bool>(dev.m_info)},
        });
      }
      return displays;
    }
  }  // namespace

  void start() {
    platf::set_thread_name("confighttp");
    const auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    const auto &tok = ::core_token::cached();
    if (!tok.ok()) {
      BOOST_LOG(fatal) << tok.error << "; refusing to start headless control plane."sv;
      lifetime::desired_exit_code.store(2);
      shutdown_event->raise(true);
      return;
    }
    const std::string token_transport {::core_token::transport_name(tok.transport)};
    const std::string core_token {tok.token};

    const auto cert_pem = file_handler::read_file(config::nvhttp.cert.c_str());
    const auto spki_sha256 = crypto::spki_sha256_id(cert_pem);
    if (spki_sha256.empty()) {
      BOOST_LOG(fatal) << "Failed to compute SPKI SHA-256 fingerprint from server certificate: "sv << config::nvhttp.cert;
      lifetime::desired_exit_code.store(3);
      shutdown_event->raise(true);
      return;
    }

    const auto http_port = net::map_port(nvhttp::PORT_HTTP);
    const auto https_port = net::map_port(nvhttp::PORT_HTTPS);
    const auto rtsp_port = net::map_port(rtsp_stream::RTSP_SETUP_PORT);

    http_server_t server;
    server.config.reuse_address = true;
    server.config.address = "127.0.0.1";
    server.config.port = 0;  // OS-assigned ephemeral loopback port

    auto handle_not_found = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }
      send_json(response, SimpleWeb::StatusCode::client_error_not_found, {{"ok", false}, {"error", "not_found"}});
    };
    server.default_resource["GET"] = handle_not_found;
    server.default_resource["POST"] = handle_not_found;
    server.default_resource["PUT"] = handle_not_found;
    server.default_resource["PATCH"] = handle_not_found;
    server.default_resource["DELETE"] = handle_not_found;

    // GET /internal/health
    server.resource["^/internal/health$"]["GET"] = [&core_token, &token_transport, &spki_sha256, http_port, https_port, rtsp_port](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      std::string display_target;
      {
        std::lock_guard lock {display_target_mutex()};
        display_target = config::video.output_name;
      }

      nlohmann::json body {
        {"ok", true},
        {"pid", static_cast<std::uint32_t>(getpid())},
        {"scheme", "http"},
        {"http_port", http_port},
        {"https_port", https_port},
        {"rtsp_port", rtsp_port},
        {"spki_sha256", spki_sha256},
        {"active_sessions", rtsp_stream::session_count()},
        {"view_only_enforced", input::is_view_only_enforced()},
        {"display_target", display_target},
        {"encoder", "videotoolbox"},
        {"token_transport", token_transport},
      };

#ifdef __APPLE__
      const auto metrics = platf::macos_telemetry::snapshot_health_metrics();
      body["engine_git_rev"] = std::string {platf::macos_telemetry::engine_git_rev()};
      body["video_state"] = std::string {platf::macos_telemetry::video_state_name()};
      body["audio_state"] = std::string {platf::macos_telemetry::audio_state_name()};
      body["audio_degraded"] = platf::macos_telemetry::audio_degraded.load(std::memory_order_relaxed);
      body["last_sc_error_code"] = platf::macos_telemetry::last_sc_error_code.load(std::memory_order_relaxed);
      body["screen_recording_granted"] = platf::is_screen_capture_allowed();
      body["accessibility_granted"] = platf::is_accessibility_allowed();
      body["capture_fps"] = metrics.capture_fps;
      body["duplicate_fps"] = metrics.duplicate_fps;
      body["vt_drop_count"] = metrics.vt_drops;
      body["enobufs_drop_count"] = metrics.enobufs_drops;
      body["capture_age_ms"] = metrics.capture_age_ms;
      body["encode_ms"] = metrics.encode_ms;
      body["pacer_ms"] = metrics.pacer_ms;
#else
      body["engine_git_rev"] = "unknown";
      body["video_state"] = "idle";
      body["audio_state"] = "idle";
      body["audio_degraded"] = false;
      body["last_sc_error_code"] = 0;
      body["capture_fps"] = 0.0;
      body["duplicate_fps"] = 0.0;
      body["vt_drop_count"] = 0;
      body["enobufs_drop_count"] = 0;
      body["capture_age_ms"] = 0.0;
      body["encode_ms"] = 0.0;
      body["pacer_ms"] = 0.0;
#endif

      send_json(response, SimpleWeb::StatusCode::success_ok, body);
    };

    // POST /internal/otp  (Apollo-compatible 180s single-use restart-free OTP pairing)
    server.resource["^/internal/otp$"]["POST"] = [&core_token, &spki_sha256](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      const std::string passphrase = payload->value("passphrase", std::string {});
      std::string client_name = payload->value("client_name", std::string {});
      if (client_name.empty()) {
        client_name = payload->value("name", std::string {"LinkPulse Client"});
      }
      std::uint32_t perm = nvhttp::PERM_FULL_CONTROL;
      if (payload->contains("perm") && (*payload)["perm"].is_number_unsigned()) {
        perm = (*payload)["perm"].get<std::uint32_t>();
      } else if (payload->value("view_only", false)) {
        perm = nvhttp::PERM_VIEW_ONLY;
      }

      const auto ticket = nvhttp::request_otp(passphrase, client_name, perm);
      if (ticket.pin.empty()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "passphrase_too_short"}});
        return;
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"pin", ticket.pin},
        {"passphrase", ticket.passphrase},
        {"client_name", ticket.client_name},
        {"expires_in_sec", ticket.expires_in_sec},
        {"ttl_seconds", ticket.expires_in_sec},
        {"host_spki_sha256", spki_sha256},
      });
    };

    // GET /internal/pin  (list pending pairings awaiting PIN approval)
    server.resource["^/internal/pin$"]["GET"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      nlohmann::json pending = nlohmann::json::array();
      for (const auto &item : nvhttp::get_pending_pairings()) {
        pending.push_back({
          {"id", item.id},
          {"name", item.name},
          {"address", item.address},
        });
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, {{"ok", true}, {"pending", pending}});
    };

    // POST /internal/pin  (4-digit PIN pairing fallback, restart-free)
    server.resource["^/internal/pin$"]["POST"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      const std::string pin_str = payload->value("pin", std::string {});
      std::string client_name = payload->value("client_name", std::string {});
      if (client_name.empty()) {
        client_name = payload->value("name", std::string {"LinkPulse Client"});
      }
      std::string pairing_id = payload->value("pairing_id", std::string {});

      if (!nvhttp::is_valid_pairing_pin(pin_str) || !nvhttp::is_valid_pairing_name(client_name)) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_pin_or_name"}});
        return;
      }

      if (pairing_id.empty()) {
        const auto pending = nvhttp::get_pending_pairings();
        if (pending.empty()) {
          send_json(response, SimpleWeb::StatusCode::client_error_conflict, {{"ok", false}, {"error", "no_pending_pairing"}});
          return;
        }
        pairing_id = pending.front().id;
      }

      const bool paired = nvhttp::pin(pairing_id, pin_str, client_name);
      if (!paired) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "pairing_failed"}});
        return;
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {{"ok", true}, {"pairing_id", pairing_id}});
    };

    // GET /internal/clients/list
    server.resource["^/internal/clients/list$"]["GET"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"clients", nvhttp::get_all_clients()},
      });
    };

    // POST /internal/clients/update_permission
    server.resource["^/internal/clients/update_permission$"]["POST"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      const std::string uuid = payload->value("uuid", std::string {});
      if (uuid.empty()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "missing_uuid"}});
        return;
      }

      std::optional<std::uint32_t> perm;
      if (payload->contains("perm") && (*payload)["perm"].is_number_unsigned()) {
        perm = (*payload)["perm"].get<std::uint32_t>();
      } else if (payload->contains("view_only") && (*payload)["view_only"].is_boolean()) {
        perm = (*payload)["view_only"].get<bool>() ? nvhttp::PERM_VIEW_ONLY : nvhttp::PERM_FULL_CONTROL;
      }

      std::optional<bool> always_vdisp;
      if (payload->contains("always_use_virtual_display") && (*payload)["always_use_virtual_display"].is_boolean()) {
        always_vdisp = (*payload)["always_use_virtual_display"].get<bool>();
      } else if (payload->contains("always_vdisp") && (*payload)["always_vdisp"].is_boolean()) {
        always_vdisp = (*payload)["always_vdisp"].get<bool>();
      }

      std::optional<bool> enabled;
      if (payload->contains("enabled") && (*payload)["enabled"].is_boolean()) {
        enabled = (*payload)["enabled"].get<bool>();
      }

      nlohmann::json updated_client;
      if (!nvhttp::update_client_permission(uuid, perm, always_vdisp, enabled, &updated_client)) {
        send_json(response, SimpleWeb::StatusCode::client_error_not_found, {{"ok", false}, {"error", "client_not_found"}});
        return;
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"client", updated_client},
      });
    };

    // POST /internal/clients/revoke
    server.resource["^/internal/clients/revoke$"]["POST"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      const std::string uuid = payload->value("uuid", std::string {});
      if (uuid.empty()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "missing_uuid"}});
        return;
      }

      const auto cert = nvhttp::get_cert_by_uuid(uuid);
      if (!nvhttp::unpair_client(uuid)) {
        send_json(response, SimpleWeb::StatusCode::client_error_not_found, {{"ok", false}, {"error", "client_not_found"}});
        return;
      }

      if (!cert.empty()) {
        rtsp_stream::terminate_sessions_by_cert(cert);
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {{"ok", true}, {"uuid", uuid}});
    };

    // GET /internal/input-mode
    server.resource["^/internal/input-mode$"]["GET"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"view_only_enforced", input::is_view_only_enforced()},
      });
    };

    // POST /internal/input-mode  (live P1 <-> P0 hot-upgrade without dropping video/audio stream)
    server.resource["^/internal/input-mode$"]["POST"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      std::optional<bool> enforced;
      if (payload->contains("view_only_enforced") && (*payload)["view_only_enforced"].is_boolean()) {
        enforced = (*payload)["view_only_enforced"].get<bool>();
      } else if (payload->contains("view_only") && (*payload)["view_only"].is_boolean()) {
        enforced = (*payload)["view_only"].get<bool>();
      }

      if (!enforced.has_value()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "missing_view_only_enforced"}});
        return;
      }

      input::set_view_only_enforced(*enforced);
      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"view_only_enforced", input::is_view_only_enforced()},
      });
    };

    // GET /internal/display-target
    server.resource["^/internal/display-target$"]["GET"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      std::string display_target;
      {
        std::lock_guard lock {display_target_mutex()};
        display_target = config::video.output_name;
      }
      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"display_target", display_target},
        {"displays", enumerate_displays_json()},
      });
    };

    // POST /internal/display-target
    server.resource["^/internal/display-target$"]["POST"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      std::string target;
      if (payload->contains("display_id")) {
        const auto &id_val = (*payload)["display_id"];
        if (id_val.is_string()) {
          target = id_val.get<std::string>();
        } else if (id_val.is_number_unsigned()) {
          target = std::to_string(id_val.get<std::uint64_t>());
        } else if (id_val.is_number_integer()) {
          const auto signed_id = id_val.get<std::int64_t>();
          if (signed_id > 0) {
            target = std::to_string(signed_id);
          }
        }
      } else if (payload->contains("output_name") && (*payload)["output_name"].is_string()) {
        target = (*payload)["output_name"].get<std::string>();
      }

      {
        std::lock_guard lock {display_target_mutex()};
        config::video.output_name = target;
      }

      // If a stream is active and a matching display index exists, trigger live capture switch.
      if (payload->contains("index") && (*payload)["index"].is_number_integer()) {
        mail::man->event<int>(mail::switch_display)->raise((*payload)["index"].get<int>());
      } else if (!target.empty()) {
        const auto names = platf::display_names(platf::mem_type_e::videotoolbox);
        for (std::size_t idx = 0; idx < names.size(); ++idx) {
          if (names[idx] == target) {
            mail::man->event<int>(mail::switch_display)->raise(static_cast<int>(idx));
            break;
          }
        }
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"display_target", target},
        {"displays", enumerate_displays_json()},
      });
    };

    // POST /internal/session/disconnect
    server.resource["^/internal/session/disconnect$"]["POST"] = [&core_token](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      const auto payload = parse_json_body(request);
      if (!payload || !payload->is_object()) {
        send_json(response, SimpleWeb::StatusCode::client_error_bad_request, {{"ok", false}, {"error", "invalid_json"}});
        return;
      }

      const std::string uuid = payload->value("uuid", std::string {});
      if (!uuid.empty()) {
        const auto cert = nvhttp::get_cert_by_uuid(uuid);
        if (!cert.empty()) {
          rtsp_stream::terminate_sessions_by_cert(cert);
        }
      } else {
        rtsp_stream::terminate_sessions();
        if (proc::proc.running() > 0) {
          proc::proc.terminate();
        }
        display_device::revert_configuration();
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {
        {"ok", true},
        {"active_sessions", rtsp_stream::session_count()},
      });
    };

    // POST /internal/shutdown
    server.resource["^/internal/shutdown$"]["POST"] = [&core_token, shutdown_event](const resp_t &response, const req_t &request) {
      if (!authorize(response, request, core_token)) {
        return;
      }

      send_json(response, SimpleWeb::StatusCode::success_ok, {{"ok", true}});

      std::thread([shutdown_event]() {
        std::this_thread::sleep_for(30ms);
        rtsp_stream::terminate_sessions();
        if (proc::proc.running() > 0) {
          proc::proc.terminate();
        }
        display_device::revert_configuration();
        shutdown_event->raise(true);
      }).detach();
    };

    auto accept_and_run = [&](http_server_t *http_server) {
      try {
        platf::set_thread_name("confighttp::ipc");
        http_server->start([&spki_sha256, http_port, https_port](const unsigned short bound_port) {
          BOOST_LOG(info) << "LinkPulse headless control IPC listening on http://127.0.0.1:"sv << bound_port;

          const nlohmann::json ready {
            {"scheme", "http"},
            {"port", bound_port},
            {"pid", static_cast<std::uint32_t>(getpid())},
            {"http_port", http_port},
            {"https_port", https_port},
            {"spki_sha256", spki_sha256},
          };
          std::fprintf(stdout, "LINKPULSE_CORE_READY %s\n", ready.dump().c_str());
          std::fflush(stdout);
        });
      } catch (const boost::system::system_error &err) {
        if (shutdown_event->peek()) {
          return;
        }
        BOOST_LOG(fatal) << "Couldn't start LinkPulse loopback control IPC server: "sv << err.what();
        shutdown_event->raise(true);
      }
    };

    std::jthread ipc_thread {accept_and_run, &server};

    shutdown_event->view();
    server.stop();
    ipc_thread.join();
  }
}  // namespace confighttp

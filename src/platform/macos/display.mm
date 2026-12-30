/**
 * @file src/platform/macos/display.mm
 * @brief Definitions for display capture on macOS.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "src/config.h"
#include "src/display_device.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/macos/av_img_t.h"
#include "src/platform/macos/display_helpers.h"
#include "src/platform/macos/engine_telemetry.h"
#include "src/platform/macos/misc.h"
#import "src/platform/macos/sc_capture.h"
#include "src/platform/macos/sc_capture_loop.h"
#include "src/platform/macos/vt_encoder.h"
#include "src/utility.h"

// Avoid conflict between AVFoundation and libavutil both defining AVMediaType
/**
 * @def AVMediaType
 * @brief Macro for AV media type.
 */
#define AVMediaType AVMediaType_FFmpeg
#include "src/video.h"
#undef AVMediaType

namespace platf {
  using namespace std::literals;

  namespace {
    std::optional<CGDirectDisplayID> parse_display_id(std::string_view display_name) {
      if (display_name.empty()) {
        return std::nullopt;
      }

      CGDirectDisplayID display_id {};
      const auto *const begin {display_name.data()};
      const auto *const end {display_name.data() + display_name.size()};
      const auto [ptr, ec] {std::from_chars(begin, end, display_id)};
      if (ec != std::errc {} || ptr != end) {
        return std::nullopt;
      }

      return display_id;
    }

    OSType videotoolbox_pixel_format(const video::config_t &config, bool is_hdr) {
      const auto colorspace {video::colorspace_from_client_config(config, is_hdr)};
      return colorspace.bit_depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }

    /**
     * @brief Derive a steady_clock capture timestamp from a sample buffer's presentation timestamp.
     *
     * The PTS is on the mach host clock, so back-dating steady_clock::now() by the frame's age on
     * that clock includes AVFoundation's internal queueing delay in the reported frame latency.
     * @param sample_buffer Sample buffer received from AVFoundation.
     * @return Capture timestamp for the frame.
     */
    std::chrono::steady_clock::time_point frame_timestamp_from_pts(CMSampleBufferRef sample_buffer) {
      auto timestamp = std::chrono::steady_clock::now();
      const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
      if (CMTIME_IS_NUMERIC(pts)) {
        const CMTime frame_age = CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()), pts);
        const double frame_age_s = CMTimeGetSeconds(frame_age);
        if (frame_age_s > 0) {
          timestamp -= std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(frame_age_s));
        }
      }
      return timestamp;
    }

    // Upper bound on how long the ScreenCaptureKit capture loop waits for a frame
    // before reporting a timeout and checking for interrupt requests again.
    constexpr auto SCKIT_FRAME_POLL_INTERVAL = std::chrono::nanoseconds {std::chrono::seconds {1}} / 60;

    /**
     * @brief Wrap a captured sample buffer into a Sunshine image.
     *
     * @param sample_buffer Sample buffer received from the capture backend.
     * @param img Image object to populate.
     * @return `true` when the sample buffer contained a usable pixel buffer.
     */
    bool process_frame(CMSampleBufferRef sample_buffer, img_t *img) {
      auto pixel_buffer = CMSampleBufferGetImageBuffer(sample_buffer);
      if (!pixel_buffer) {
        return false;
      }

      auto new_sample_buffer = std::make_shared<av_sample_buf_t>(sample_buffer);
      auto new_pixel_buffer = std::make_shared<av_pixel_buf_t>(new_sample_buffer->buf);

      auto av_img = (av_img_t *) img;

      auto old_data_retainer = std::make_shared<temp_retain_av_img_t>(
        av_img->sample_buffer,
        av_img->pixel_buffer,
        img->data
      );

      av_img->sample_buffer = new_sample_buffer;
      av_img->pixel_buffer = new_pixel_buffer;
      // VideoToolbox encodes directly from the IOSurface-backed CVPixelBuffer on GPU;
      // leave CPU pointer null to avoid per-frame CVPixelBufferLockBaseAddress stalls.
      img->data = nullptr;

      img->width = (int) CVPixelBufferGetWidth(new_pixel_buffer->buf);
      img->height = (int) CVPixelBufferGetHeight(new_pixel_buffer->buf);
      img->row_pitch = 0;
      img->pixel_pitch = 0;
      img->frame_timestamp = frame_timestamp_from_pts(sample_buffer);

      old_data_retainer = nullptr;
      return true;
    }

    /**
     * @brief Synthesize a blank frame for capture backends that only deliver frames on screen changes.
     *
     * @param img Image object to populate.
     * @param width Frame width in pixels.
     * @param height Frame height in pixels.
     * @param pixel_format Pixel format of the synthesized frame.
     * @param backend_name Capture backend name used in log messages.
     * @return 0 on success; nonzero on failure.
     */
    int make_dummy_img(img_t *img, int width, int height, OSType pixel_format, std::string_view backend_name) {
      CVPixelBufferRef pixel_buffer = nullptr;
      NSDictionary *attrs = @{
        (NSString *) kCVPixelBufferIOSurfacePropertiesKey: @ {},
      };

      auto status = CVPixelBufferCreate(
        kCFAllocatorDefault,
        width,
        height,
        pixel_format,
        (__bridge CFDictionaryRef) attrs,
        &pixel_buffer
      );

      if (status != kCVReturnSuccess || !pixel_buffer) {
        BOOST_LOG(error) << backend_name << " dummy_img: failed to create pixel buffer"sv;
        return 1;
      }

      display_helpers::fill_black(pixel_buffer);

      CMVideoFormatDescriptionRef format_desc = nullptr;
      status = CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, &format_desc);
      if (status != noErr || !format_desc) {
        CVPixelBufferRelease(pixel_buffer);
        BOOST_LOG(error) << backend_name << " dummy_img: failed to create format description"sv;
        return 1;
      }

      CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
      CMSampleBufferRef sample_buffer = nullptr;
      status = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, YES, nullptr, nullptr, format_desc, &timing, &sample_buffer);
      CFRelease(format_desc);

      if (status != noErr || !sample_buffer) {
        CVPixelBufferRelease(pixel_buffer);
        BOOST_LOG(error) << backend_name << " dummy_img: failed to create sample buffer"sv;
        return 1;
      }

      auto ret = process_frame(sample_buffer, img) ? 0 : 1;
      CFRelease(sample_buffer);
      CVPixelBufferRelease(pixel_buffer);

      return ret;
    }

    /**
     * @brief Frame source adapter exposing an SCCapture controller to the capture loop.
     */
    class sc_frame_source_t: public sckit::frame_source_t {
    public:
      /**
       * @brief Wrap a capture controller.
       *
       * @param capture Controller owned by the display; it must outlive the adapter.
       * @param display_id CoreGraphics display identifier for HDR transition checks.
       * @param initial_hdr Whether this display initialized in HDR mode.
       * @param watch_hdr_changes Whether to poll for runtime HDR toggles.
       */
      sc_frame_source_t(SCCapture *capture, CGDirectDisplayID display_id, bool initial_hdr, bool watch_hdr_changes):
          capture(capture),
          display_id(display_id),
          initial_hdr(initial_hdr),
          watch_hdr_changes(watch_hdr_changes),
          last_hdr_check(std::chrono::steady_clock::now()) {
      }

      ~sc_frame_source_t() override {
        release_frame_signal();
      }

      bool start(bool cursor_visible) override {
        if (![capture captureVideoWithCursor:cursor_visible]) {
          BOOST_LOG(error) << "SCCapture failed to start the capture stream"sv;
          return false;
        }

        frame_signal = capture.frameSignal;
        if (!frame_signal) {
          BOOST_LOG(error) << "SCCapture failed to create frame signal"sv;
          [capture stopCapture];
          return false;
        }
        dispatch_retain(frame_signal);
        return true;
      }

      [[nodiscard]] bool hdr_start_failed() const override {
        return capture.hdrStartFailed;
      }

      void update_cursor_visibility(bool cursor_visible) override {
        [capture updateCursorVisibility:cursor_visible];
      }

      void wait_frame(std::chrono::nanoseconds timeout) override {
        dispatch_semaphore_wait(frame_signal, dispatch_time(DISPATCH_TIME_NOW, timeout.count()));
      }

      [[nodiscard]] bool stopped() const override {
        if (capture.streamFailed) {
          return true;
        }

        if (watch_hdr_changes) {
          const auto now = std::chrono::steady_clock::now();
          if (now - last_hdr_check >= 1s) {
            last_hdr_check = now;
            if (display_helpers::is_display_hdr(display_id) != initial_hdr) {
              hdr_changed = true;
              return true;
            }
          }
        }

        return false;
      }

      /**
       * @brief Report whether capture detected a runtime SDR/HDR capability transition.
       *
       * @return `true` when the captured display changed between SDR and HDR while streaming.
       */
      [[nodiscard]] bool hdr_state_changed() const {
        return hdr_changed;
      }

      CMSampleBufferRef copy_latest_sample_buffer() override {
        return [capture copyLatestSampleBuffer];
      }

      void stop() override {
        [capture stopCapture];
        release_frame_signal();
      }

    private:
      /**
       * @brief Drop the retained frame semaphore, if any.
       */
      void release_frame_signal() {
        if (frame_signal) {
          dispatch_release(frame_signal);
          frame_signal = nullptr;
        }
      }

      SCCapture *capture;  ///< Borrowed capture controller.
      CGDirectDisplayID display_id;  ///< Captured display ID for HDR change checks.
      bool initial_hdr;  ///< HDR mode active when this display was initialized.
      bool watch_hdr_changes;  ///< Whether runtime HDR toggles should trigger reinit.
      mutable std::chrono::steady_clock::time_point last_hdr_check;  ///< Timestamp of the most recent HDR poll.
      mutable bool hdr_changed {false};  ///< Set when an SDR<->HDR transition was detected.
      dispatch_semaphore_t frame_signal {};  ///< Frame-arrival semaphore, retained while the stream runs.
    };
  }  // namespace

  /**
   * @brief Ref-counted Objective-C owner for `SCCapture` and its `capture_started` barrier.
   *
   * Shared via `std::weak_ptr` into VideoToolbox callbacks so display teardown (including
   * `ASYNC_TEARDOWN`) can never leave a dangling raw `SCCapture *` pointer.
   */
  struct sc_capture_handle_t {
    SCCapture *capture {};  ///< Retained ScreenCaptureKit capture controller.
    std::atomic<bool> capture_started {false};  ///< Set once shared capture begins.

    explicit sc_capture_handle_t(SCCapture *cap):
        capture(cap ? [cap retain] : nil) {
    }

    ~sc_capture_handle_t() {
      if (capture) {
        [capture stopCapture];
        [capture release];
        capture = nil;
      }
    }

    sc_capture_handle_t(const sc_capture_handle_t &) = delete;
    sc_capture_handle_t &operator=(const sc_capture_handle_t &) = delete;
  };

  /**
   * @brief ScreenCaptureKit-based macOS display capture source (Apple Silicon / macOS 15+ only).
   */
  struct sc_display_t: public display_t {
    std::shared_ptr<sc_capture_handle_t> capture_handle;  ///< Owned ScreenCaptureKit capture handle.
    CGDirectDisplayID display_id {};  ///< Display ID.
    std::optional<SS_HDR_METADATA> hdr_metadata;  ///< Snapshotted HDR metadata when initialized in HDR mode.
    bool watch_hdr_changes {false};  ///< Whether runtime HDR toggles should trigger display reinitialization.
    std::unique_ptr<display_device::DisplayPowerGuardInterface> display_power_guard;  ///< Display power guard.

    ~sc_display_t() override = default;

    [[nodiscard]] bool uses_ephemeral_images() const override {
      return true;
    }

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, const std::atomic<bool> *cursor) override {
      if (!capture_handle || !capture_handle->capture) {
        return capture_e::capture_error;
      }
      capture_handle->capture_started.store(true, std::memory_order_release);
      sc_frame_source_t source {capture_handle->capture, display_id, is_hdr(), watch_hdr_changes};
      auto &policy = sckit::backend_policy();

      const auto status = sckit::run_capture_loop(source, policy, push_captured_image_cb, pull_free_image_cb, process_frame, SCKIT_FRAME_POLL_INTERVAL, *cursor);
      if (status == capture_e::reinit) {
        macos_telemetry::set_video_state(macos_telemetry::video_state_e::reinit);
        if (policy.hdr_capture_failed()) {
          BOOST_LOG(warning) << "SCCapture HDR stream could not be started; reinitializing capture in SDR"sv;
        } else if (source.hdr_state_changed()) {
          BOOST_LOG(info) << "Display HDR state changed; reinitializing capture"sv;
        } else {
          BOOST_LOG(warning) << "SCCapture stream failed; reinitializing capture"sv;
        }
      }
      return status;
    }

    std::shared_ptr<img_t> alloc_img() override {
      return std::make_shared<av_img_t>();
    }

    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e /*pix_fmt*/) override {
      BOOST_LOG(error) << "Software AVCodec encoding is disabled on Apple Silicon; use VideoToolbox."sv;
      return nullptr;
    }

    std::unique_ptr<vt_encode_device_t> make_vt_encode_device(pix_fmt_e pix_fmt) override {
      const bool hdr_capture = is_hdr();
      std::weak_ptr<sc_capture_handle_t> handle_wp = capture_handle;
      return vt::make_encode_device(
        pix_fmt,
        [handle_wp](int width, int height) {
          if (const auto handle = handle_wp.lock();
              handle && handle->capture && !handle->capture_started.load(std::memory_order_acquire)) {
            [handle->capture setFrameWidth:width frameHeight:height];
          }
        },
        [hdr_capture, handle_wp](int pixel_format) {
          const auto handle = handle_wp.lock();
          if (!handle || !handle->capture || handle->capture_started.load(std::memory_order_acquire)) {
            return;
          }
          if (hdr_capture && pixel_format != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
            return;
          }
          handle->capture.pixelFormat = pixel_format;
        }
      );
    }

    bool is_hdr() override {
      return hdr_metadata.has_value();
    }

    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      std::memset(&metadata, 0, sizeof(metadata));
      if (!hdr_metadata) {
        return false;
      }
      metadata = *hdr_metadata;
      return true;
    }

    int dummy_img(img_t *img) override {
      if (!platf::is_screen_capture_allowed() || !capture_handle || !capture_handle->capture) {
        return 1;
      }

      // ScreenCaptureKit only delivers frames on screen updates, so synthesize a blank frame
      // instead of waiting for one.
      SCCapture *sc_capture = capture_handle->capture;
      return make_dummy_img(img, sc_capture.frameWidth, sc_capture.frameHeight, sc_capture.pixelFormat, "SCCapture"sv);
    }
  };

  std::shared_ptr<display_t> display(platf::mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    if (hwdevice_type != platf::mem_type_e::videotoolbox) {
      BOOST_LOG(error) << "Apple Silicon LinkPulse engine only supports VideoToolbox hardware capture."sv;
      return nullptr;
    }

    if (!platf::is_screen_capture_allowed()) {
      macos_telemetry::record_sc_error(-3801);
      macos_telemetry::set_video_state(macos_telemetry::video_state_e::error);
      BOOST_LOG(warning) << "Screen Recording permission not granted; skipping ScreenCaptureKit initialization."sv;
      return nullptr;
    }

    BOOST_LOG(debug) << "Waking display for capture selector ["sv << display_name << ']';
    if (!display_device::wake_display(display_name, 1s)) {
      BOOST_LOG(debug) << "Display wake attempt did not expose the requested display ["sv << display_name << ']';
    }

    auto display_power_guard = display_device::keep_display_awake("LinkPulse display capture");
    if (display_power_guard) {
      BOOST_LOG(debug) << "Keeping display awake for capture"sv;
    } else {
      BOOST_LOG(debug) << "Unable to create display sleep prevention assertion"sv;
    }

    // Default to main display
    CGDirectDisplayID display_id = CGMainDisplayID();

    if (const auto configured_display_id {parse_display_id(display_name)}) {
      display_id = *configured_display_id;
    } else if (!display_name.empty()) {
      BOOST_LOG(warning) << "Configured display ["sv << display_name
                         << "] is not a valid macOS capture display id. Falling back to main display ["sv
                         << display_id << "]."sv;
    }

    BOOST_LOG(info) << "Configuring selected display ("sv << display_id << ") for ScreenCaptureKit + VideoToolbox"sv;

    // Drain any transient start failure flag (no AVFoundation fallback on Apple Silicon).
    (void) sckit::backend_policy().take_stream_start_failure();

    if (![SCCapture isAvailable]) {
      macos_telemetry::set_video_state(macos_telemetry::video_state_e::error);
      BOOST_LOG(error) << "ScreenCaptureKit is unavailable on this macOS version."sv;
      return nullptr;
    }

    auto display = std::make_shared<sc_display_t>();
    display->display_id = display_id;
    display->display_power_guard = std::move(display_power_guard);
    SCCapture *raw_capture = [[SCCapture alloc] initWithDisplay:display_id frameRate:config.framerate];

    if (!raw_capture) {
      macos_telemetry::set_video_state(macos_telemetry::video_state_e::error);
      BOOST_LOG(error) << "SCCapture setup failed."sv;
      return nullptr;
    }

    display->capture_handle = std::make_shared<sc_capture_handle_t>(raw_capture);
    [raw_capture release];
    SCCapture *sc_capture = display->capture_handle->capture;

    display->width = sc_capture.frameWidth;
    display->height = sc_capture.frameHeight;
    display_helpers::init_display_geometry(*display, display_id);

    const bool hdr_fallback {sckit::backend_policy().take_hdr_capture_failure_for(hwdevice_type, config.dynamicRange)};
    const bool want_hdr {display_helpers::should_capture_hdr(hdr_fallback, config.dynamicRange)};
    if (want_hdr) {
      SS_HDR_METADATA metadata {};
      if (display_helpers::get_display_hdr_metadata(display_id, metadata)) {
        display->hdr_metadata = metadata;
      }
    }
    const bool hdr_active {want_hdr && display->is_hdr()};
    display->watch_hdr_changes = want_hdr && display_helpers::supports_hdr_capture();
    const auto pixel_format {videotoolbox_pixel_format(config, hdr_active)};
    [sc_capture setFrameWidth:config.width frameHeight:config.height];
    sc_capture.pixelFormat = pixel_format;
    sc_capture.hdrEnabled = hdr_active ? YES : NO;

    return display;
  }

  std::vector<std::string> display_names(mem_type_e hwdevice_type) {
    std::vector<std::string> display_names;
    if (hwdevice_type != platf::mem_type_e::videotoolbox) {
      return display_names;
    }

    const auto devices {display_device::enumerate_devices()};
    display_names.reserve(devices.size());
    for (const auto &device : devices) {
      if (!device.m_display_name.empty()) {
        display_names.emplace_back(device.m_display_name);
      }
    }

    return display_names;
  }

  /**
   * @brief Report whether encoder backends should be probed again before streaming.
   *
   * @return Always `true` because macOS GPU changes are not tracked by this backend.
   */
  bool needs_encoder_reenumeration() {
    // We don't track GPU state, so we will always reenumerate. Fortunately, it is fast on macOS.
    return true;
  }
}  // namespace platf

/**
 * @file src/platform/macos/microphone.mm
 * @brief Core Audio Process Tap audio capture on macOS (no BlackHole/AVFoundation fallback).
 *
 * When Process Tap setup fails (e.g., missing System Audio Recording permission), microphone()
 * returns nullptr and records audio_degraded = true so src/audio.cpp enters A4 muted keep-alive
 * while video streaming proceeds normally without blocking or black screen.
 */
// local includes
#include "src/audio.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/macos/av_audio.h"
#include "src/platform/macos/engine_telemetry.h"

namespace platf {
  using namespace std::literals;

  struct av_mic_t: public mic_t {
    AVAudio *av_audio_capture {};
    double bytes_per_ms = 0;
    std::chrono::steady_clock::time_point last_drop_report {};
    double pending_dropped_ms = 0;

    ~av_mic_t() override {
      [av_audio_capture release];
      macos_telemetry::set_audio_state(macos_telemetry::audio_state_e::idle, false);
    }

    capture_e sample(std::vector<float> &sample_in) override {
      const uint32_t neededBytes = static_cast<uint32_t>(sample_in.size() * sizeof(float));
      uint8_t *dst = reinterpret_cast<uint8_t *>(sample_in.data());

      uint32_t remaining = neededBytes;

      while (remaining > 0) {
        uint32_t avail = 0;
        void *tail = TPCircularBufferTail(&av_audio_capture->audioSampleBuffer, &avail);

        if (avail == 0) {
          dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC);
          if (dispatch_semaphore_wait(av_audio_capture->audioSemaphore, timeout) != 0) {
            BOOST_LOG(warning) << "Audio sample timeout - no audio data received within 5 seconds"sv;
            std::fill(sample_in.begin(), sample_in.end(), 0.0f);
            return capture_e::timeout;
          }
          continue;
        }

        const uint32_t toCopy = (avail < remaining) ? avail : remaining;
        std::memcpy(dst, tail, toCopy);
        TPCircularBufferConsume(&av_audio_capture->audioSampleBuffer, toCopy);

        dst += toCopy;
        remaining -= toCopy;
      }

      const auto dropped_bytes = [av_audio_capture takeDroppedBytes];
      const double dropped_ms = bytes_per_ms > 0 ? dropped_bytes / bytes_per_ms : 0;
      if (auto report = audio::lost_audio_report(dropped_ms, "capture fell behind and the ring buffer filled"sv, std::chrono::steady_clock::now(), last_drop_report, pending_dropped_ms)) {
        BOOST_LOG(warning) << *report;
      }
      return capture_e::ok;
    }
  };

  struct macos_audio_control_t: public audio_control_t {
  public:
    int set_sink(const std::string & /*sink*/) override {
      return 0;
    }

    std::unique_ptr<mic_t> microphone(
      const std::uint8_t * /*mapping*/,
      int channels,
      std::uint32_t sample_rate,
      std::uint32_t frame_size,
      bool /*continuous_audio*/,
      bool host_audio_enabled
    ) override {
      auto mic = std::make_unique<av_mic_t>();
      mic->av_audio_capture = [[AVAudio alloc] init];
      mic->bytes_per_ms = sample_rate * channels * sizeof(float) / 1000.0;
      mic->av_audio_capture.hostAudioEnabled = host_audio_enabled ? YES : NO;

      BOOST_LOG(info) << "Starting Core Audio Process Tap ("sv << sample_rate << "Hz, "sv << frame_size << " frames, "sv << channels << " ch, host_audio="sv << (host_audio_enabled ? "unmuted"sv : "muted"sv) << ")"sv;

      if ([mic->av_audio_capture setupSystemTap:sample_rate frameSize:frame_size channels:static_cast<UInt8>(channels)] != 0) {
        BOOST_LOG(warning) << "Core Audio Process Tap unavailable; entering A4 muted keep-alive (video continues unaffected)."sv;
        macos_telemetry::set_audio_state(macos_telemetry::audio_state_e::unavailable_muted, true);
        return nullptr;
      }

      macos_telemetry::set_audio_state(macos_telemetry::audio_state_e::running, false);
      return mic;
    }

    bool is_sink_available(const std::string & /*sink*/) override {
      return true;
    }

    std::optional<sink_t> sink_info() override {
      sink_t sink;
      return sink;
    }
  };

  std::optional<audio_sink_map_t> audio_sinks() {
    // Core Audio Process Tap only; no legacy AVFoundation / BlackHole sink enumeration.
    return audio_sink_map_t {};
  }

  std::unique_ptr<audio_control_t> audio_control() {
    return std::make_unique<macos_audio_control_t>();
  }
}  // namespace platf

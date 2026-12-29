/**
 * @file src/platform/macos/av_img_t.h
 * @brief Declarations for AV image types on macOS.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

// platform includes
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

// local includes
#include "src/platform/common.h"

namespace platf {
  /**
   * @brief CoreMedia sample buffer retained by an AV image wrapper.
   */
  struct av_sample_buf_t {
    CMSampleBufferRef buf;  ///< Retained CoreMedia sample buffer.

    /**
     * @brief Retain a CoreMedia sample buffer for captured-image lifetime.
     *
     * @param buf Sample buffer received from AVFoundation.
     */
    explicit av_sample_buf_t(CMSampleBufferRef buf):
        buf((CMSampleBufferRef) CFRetain(buf)) {
    }

    ~av_sample_buf_t() {
      if (buf != nullptr) {
        CFRelease(buf);
      }
    }
  };

  /**
   * @brief CoreVideo pixel buffer retained by an AV image wrapper.
   */
  struct av_pixel_buf_t {
    CVPixelBufferRef buf;  ///< Pixel buffer extracted from the sample buffer.

    // Constructor
    /**
     * @brief Extract the sample buffer's pixel buffer without locking its CPU base address.
     *
     * VideoToolbox encodes directly from the GPU/IOSurface-backed pixel buffer, so
     * CPU read locking is deferred lazily until `data()` is explicitly called.
     *
     * @param sb Sample buffer that owns the image data.
     */
    explicit av_pixel_buf_t(CMSampleBufferRef sb):
        buf(sb != nullptr ? CMSampleBufferGetImageBuffer(sb) : nullptr) {
    }

    av_pixel_buf_t(const av_pixel_buf_t &) = delete;
    av_pixel_buf_t &operator=(const av_pixel_buf_t &) = delete;
    av_pixel_buf_t(av_pixel_buf_t &&) = delete;
    av_pixel_buf_t &operator=(av_pixel_buf_t &&) = delete;

    /**
     * @brief Lazily lock the Core Video pixel buffer for read-only CPU access and return its base address.
     *
     * @return Pointer to the first byte of image data in the pixel buffer, or `nullptr` if unavailable or locking failed.
     */
    [[nodiscard]] std::uint8_t *data() const {
      if (buf == nullptr) {
        return nullptr;
      }
      std::call_once(lock_once, [this]() {
        if (CVPixelBufferLockBaseAddress(buf, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
          locked.store(true, std::memory_order_release);
        }
      });
      if (!locked.load(std::memory_order_acquire)) {
        return nullptr;
      }
      return static_cast<std::uint8_t *>(CVPixelBufferGetBaseAddress(buf));
    }

    /**
     * @brief Report whether the pixel buffer currently holds a read-only CPU base-address lock.
     *
     * @return `true` once `data()` has successfully locked the buffer.
     */
    [[nodiscard]] bool is_cpu_locked() const noexcept {
      return locked.load(std::memory_order_acquire);
    }

    // Destructor
    ~av_pixel_buf_t() {
      if (buf != nullptr && locked.load(std::memory_order_acquire)) {
        CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
      }
    }

  private:
    mutable std::once_flag lock_once;  ///< Guards one-time lazy read-only CPU lock.
    mutable std::atomic<bool> locked {false};  ///< Set only when `CVPixelBufferLockBaseAddress` succeeded.
  };

  /**
   * @brief Captured macOS image backed by an AV sample buffer.
   */
  struct av_img_t: img_t {
    std::shared_ptr<av_sample_buf_t> sample_buffer;  ///< Retained AVFoundation sample buffer for the captured frame.
    std::shared_ptr<av_pixel_buf_t> pixel_buffer;  ///< Retained CoreVideo pixel buffer extracted from the sample.
  };

  /**
   * @brief Temporary retain wrapper used while AV image data is borrowed.
   */
  struct temp_retain_av_img_t {
    std::shared_ptr<av_sample_buf_t> sample_buffer;  ///< Sample buffer kept alive while `data` is borrowed.
    std::shared_ptr<av_pixel_buf_t> pixel_buffer;  ///< Pixel buffer kept locked while `data` is borrowed.
    uint8_t *data;  ///< Pointer to the locked pixel buffer bytes.

    /**
     * @brief Construct a temporary AV image retain wrapper.
     *
     * @param sb Sample buffer to retain.
     * @param pb Pixel buffer to retain.
     * @param dt Image data pointer.
     */
    temp_retain_av_img_t(
      std::shared_ptr<av_sample_buf_t> sb,
      std::shared_ptr<av_pixel_buf_t> pb,
      uint8_t *dt
    ):
        sample_buffer(std::move(sb)),
        pixel_buffer(std::move(pb)),
        data(dt) {
    }
  };
}  // namespace platf

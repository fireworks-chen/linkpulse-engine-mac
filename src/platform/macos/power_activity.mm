/**
 * @file src/platform/macos/power_activity.mm
 * @brief Objective-C++ implementation of macOS latency-critical process activity guard (MRC).
 */

// platform includes
#import <Foundation/Foundation.h>

// local includes
#include "src/logging.h"
#include "src/platform/macos/power_activity.h"

namespace platf::macos {
  using namespace std::literals;

  scoped_power_activity_t::scoped_power_activity_t(const char *reason) {
    @autoreleasepool {
      NSString *ns_reason = (reason && reason[0] != '\0')
                              ? [NSString stringWithUTF8String:reason]
                              : @"LinkPulse active remote stream";
      if (!ns_reason) {
        ns_reason = @"LinkPulse active remote stream";
      }
      const NSActivityOptions options =
        NSActivityLatencyCritical | NSActivityUserInitiatedAllowingIdleSystemSleep;
      id<NSObject> activity = [[NSProcessInfo processInfo] beginActivityWithOptions:options
                                                                             reason:ns_reason];
      if (activity) {
        // Explicit retain under MRC (-fno-objc-arc) so the token outlives this autoreleasepool.
        token_ = static_cast<void *>([activity retain]);
        BOOST_LOG(info) << "Acquired macOS NSActivityLatencyCritical assertion for active stream"sv;
      } else {
        BOOST_LOG(warning) << "NSProcessInfo beginActivityWithOptions returned nil"sv;
      }
    }
  }

  scoped_power_activity_t::~scoped_power_activity_t() {
    reset();
  }

  scoped_power_activity_t::scoped_power_activity_t(scoped_power_activity_t &&other) noexcept:
      token_(other.token_) {
    other.token_ = nullptr;
  }

  scoped_power_activity_t &scoped_power_activity_t::operator=(scoped_power_activity_t &&other) noexcept {
    if (this != &other) {
      reset();
      token_ = other.token_;
      other.token_ = nullptr;
    }
    return *this;
  }

  bool scoped_power_activity_t::active() const noexcept {
    return token_ != nullptr;
  }

  void scoped_power_activity_t::reset() noexcept {
    if (!token_) {
      return;
    }
    @autoreleasepool {
      id<NSObject> activity = static_cast<id<NSObject>>(token_);
      token_ = nullptr;
      [[NSProcessInfo processInfo] endActivity:activity];
      [activity release];
      BOOST_LOG(info) << "Released macOS NSActivityLatencyCritical assertion"sv;
    }
  }
}  // namespace platf::macos

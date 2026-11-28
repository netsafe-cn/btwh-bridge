// The boot guard's decisions, separated from the flash.
//
// Why this file exists: boot_guard.cpp cannot run on a host - it needs otadata, partition tables
// and esp_restart() - so its decisions were the only branch in the firmware with real
// consequences ("count this attempt", "go back to the other slot", "stand down") and no test at
// all. Everything below is arithmetic on plain values, so the board and the host runner execute
// the same code and a wrong threshold fails in CI instead of on somebody's wall.
#pragma once
#ifndef BTWH_NET_GUARD_POLICY_H
#define BTWH_NET_GUARD_POLICY_H

#include <stdint.h>

#include "net/selftest.h"

namespace net {
namespace guard {

// Boot 1 is the restart the install itself performs, so "attempts > kMaxAttempts" fires on the
// fourth boot of the written slot - about six minutes with the deadline below.
constexpr uint8_t  kMaxAttempts      = 3;
constexpr uint32_t kHealthDeadlineMs = 120000;

enum class Action : uint8_t {
  kIdle,        // not armed: nothing to do
  kDisarm,      // the guard no longer applies
  kCount,       // this attempt was counted; keep running and wait for health
  kSwitchBack,  // attempts exhausted and the other slot holds an image
};

struct BootInput {
  bool    armed;
  bool    runningKnown;     // esp_ota_get_running_partition() returned a partition
  bool    runningIsTarget;  // ... and it is the one the install wrote
  uint8_t attempts;         // counter as stored in NVS
  bool    otherHoldsImage;  // the fallback slot starts with the image magic
};

struct BootOutcome {
  Action  action;
  uint8_t attempts;         // value to store
};

inline BootOutcome decideAtBoot(const BootInput& in) {
  if (!in.armed)           return BootOutcome{Action::kIdle, in.attempts};
  if (!in.runningKnown)    return BootOutcome{Action::kDisarm, 0};
  if (!in.runningIsTarget) return BootOutcome{Action::kDisarm, 0};

  // Saturate instead of wrapping: 255 means "long broken", and a wrap to zero would read as a
  // freshly installed image.
  const uint8_t n = in.attempts < 255 ? static_cast<uint8_t>(in.attempts + 1) : uint8_t{255};
  if (n > kMaxAttempts) {
    return in.otherHoldsImage ? BootOutcome{Action::kSwitchBack, 0}
                              : BootOutcome{Action::kDisarm, n};
  }
  return BootOutcome{Action::kCount, n};
}

// The restart that makes the next boot count as another attempt. Deliberately not folded into
// decideAtBoot: one runs at boot, the other from the main loop.
inline bool shouldRestartOnTimeout(bool armed, bool healthy, uint32_t elapsedMs) {
  return armed && !healthy && elapsedMs >= kHealthDeadlineMs;
}

SelfTestResult runSelfTest(LogFn log, void* ctx);

}  // namespace guard
}  // namespace net

#endif  // BTWH_NET_GUARD_POLICY_H

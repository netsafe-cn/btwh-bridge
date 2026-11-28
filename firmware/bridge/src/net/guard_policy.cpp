// Tests for the boot guard's decisions. Case numbers match the branches in guard_policy.h; if a
// threshold ever moves, the expectation that moves with it is written down here rather than in
// somebody's memory of a bench session.
#include "net/guard_policy.h"

#include <stdio.h>
#include <string.h>

namespace net {
namespace guard {

namespace {

struct Tally {
  int total;
  int failed;
  LogFn log;
  void* ctx;
};

void check(Tally& t, bool ok, const char* what, const char* detail) {
  t.total++;
  if (ok) return;
  t.failed++;
  if (!t.log) return;
  char line[160];
  snprintf(line, sizeof(line), "  x %s%s%s", what, detail && detail[0] ? " - " : "",
           detail ? detail : "");
  t.log(t.ctx, line);
}

const char* actionName(Action a) {
  switch (a) {
    case Action::kIdle:       return "idle";
    case Action::kDisarm:     return "disarm";
    case Action::kCount:      return "count";
    case Action::kSwitchBack: return "switch-back";
  }
  return "?";
}

// Compare an outcome against what the policy promised, logging the surprise in words.
void expect(Tally& t, BootOutcome got, Action wantAction, uint8_t wantAttempts, const char* what) {
  char detail[100];
  snprintf(detail, sizeof(detail), "got %s/%u, wanted %s/%u", actionName(got.action),
           (unsigned)got.attempts, actionName(wantAction), (unsigned)wantAttempts);
  check(t, got.action == wantAction && got.attempts == wantAttempts, what, detail);
}

}  // namespace

SelfTestResult runSelfTest(LogFn log, void* ctx) {
  Tally t{0, 0, log, ctx};

  // 1. Not armed - a normal boot must not touch the counter.
  expect(t, decideAtBoot({false, true, true, 2, true}), Action::kIdle, 2, "not armed leaves the counter alone");

  // 2. No running partition: nothing to judge, and a stale counter must not survive into the
  //    next install.
  expect(t, decideAtBoot({true, false, false, 2, true}), Action::kDisarm, 0,
         "unknown running partition disarms and clears");

  // 3. Running the other slot. This is the everyday case where a USB flash moved the boot
  //    partition while the guard was armed: whatever runs now is not the image under test.
  expect(t, decideAtBoot({true, true, false, 2, true}), Action::kDisarm, 0,
         "running the other slot disarms");

  // 4-6. The counter climbs, and keeps climbing to kMaxAttempts (3) before anything happens.
  expect(t, decideAtBoot({true, true, true, 0, true}), Action::kCount, 1, "first boot counts 1");
  expect(t, decideAtBoot({true, true, true, 1, true}), Action::kCount, 2, "second counts 2");
  expect(t, decideAtBoot({true, true, true, 2, true}), Action::kCount, 3, "third counts 3");

  // 7. The fourth boot is the one that gives up - but only if there is somewhere to go.
  expect(t, decideAtBoot({true, true, true, 3, true}), Action::kSwitchBack, 0,
         "fourth boot with a fallback switches back");
  expect(t, decideAtBoot({true, true, true, 3, false}), Action::kDisarm, 4,
         "fourth boot with no fallback stays put");

  // 8. Saturation: a counter that reached the top must not wrap to 0, which would read as a
  //    fresh image and make the guard count to three all over again.
  expect(t, decideAtBoot({true, true, true, 255, true}), Action::kSwitchBack, 0,
         "255 does not wrap");

  // 9-11. The deadline is the only thing that turns "no CONNACK" into a restart.
  check(t, !shouldRestartOnTimeout(true, false, kHealthDeadlineMs - 1), "not yet at the deadline", "");
  check(t, shouldRestartOnTimeout(true, false, kHealthDeadlineMs), "restart at the deadline", "");
  check(t, !shouldRestartOnTimeout(true, true, kHealthDeadlineMs * 10), "health cancels the restart", "");
  check(t, !shouldRestartOnTimeout(false, false, kHealthDeadlineMs * 10), "disarmed never restarts", "");

  return SelfTestResult{t.total, t.failed};
}

}  // namespace guard
}  // namespace net

// ViewportGeometry: the transcript's scroll arithmetic — the pin target,
// the clamp, and the wheel.
//
// The arithmetic is PURE so it can be pinned without a terminal: the
// transcript's own tailOffset(), the scrollBy clamp, the drag clamp and
// the wheel must all agree on ONE target (the pin's +1 window), and the
// wheel must move the ACTIVE view (the focused lane's own offset).
#include <cstdio>
#include <optional>

#include "tui/viewport_geometry.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::clampOffset;
using nexus::deriveFollow;
using nexus::releaseRearmsFollow;
using nexus::tailOffsetFor;
using nexus::wheelOffset;

int main() {
  // --- the pin target: the content's last row sits ONE row above the input
  //     line (the operator's 2026-10-18 ruling); 0 when everything fits.
  CHECK(tailOffsetFor(100, 20) == 81);  // 100 - 20 + 1
  CHECK(tailOffsetFor(21, 20) == 2);    // 21 - 20 + 1
  CHECK(tailOffsetFor(20, 20) == 0);    // the content fits exactly
  CHECK(tailOffsetFor(10, 20) == 0);    // the content fits
  CHECK(tailOffsetFor(0, 20) == 0);
  CHECK(tailOffsetFor(100, 0) == 0);    // no viewport yet

  // --- the clamp: [0, tailOffset].
  CHECK(clampOffset(-5, 100, 20) == 0);
  CHECK(clampOffset(500, 100, 20) == 81);
  CHECK(clampOffset(40, 100, 20) == 40);
  CHECK(clampOffset(5, 10, 20) == 0);   // the content fits -> pinned at 0
  CHECK(clampOffset(-1, 0, 20) == 0);

  // --- the wheel: up/down move three rows and clamp to the pin target.
  CHECK(wheelOffset(50, -1, 100, 20) == 47);
  CHECK(wheelOffset(50, 1, 100, 20) == 53);
  CHECK(wheelOffset(0, -1, 100, 20) == 0);
  CHECK(wheelOffset(81, 1, 100, 20) == 81);   // the pin target holds
  CHECK(wheelOffset(78, 1, 100, 20) == 81);   // clamped AT the pin target
  CHECK(wheelOffset(0, 1, 10, 20) == 0);      // the content fits -> no scroll
  CHECK(wheelOffset(10, -1, 100, 20) == 7);   // three rows, not one

  // --- the RELEASE's re-arm gate (the 2026-11-24 live proof's fix).
  //
  // The explicit bottom gesture is a DRAG that ended at the bottom — the
  // one drag-side path allowed to re-arm the tail-follow. A plain CLICK
  // (press + release, no movement) is NOT that gesture: the click's own
  // side effect (a toggle's row anchor) moves the offset, and the layout
  // has not run since the expansion — so the offset is compared against a
  // STALE tail and the click reads as "at the bottom".
  CHECK(!releaseRearmsFollow(false, 81, 81));   // a click at the tail
  CHECK(!releaseRearmsFollow(false, 5, 0));      // a click after an anchor
  CHECK(!releaseRearmsFollow(false, 0, 0));      // a click, everything fits
  CHECK(releaseRearmsFollow(true, 81, 81));      // a drag that ended at the tail
  CHECK(releaseRearmsFollow(true, 80, 81));      // a drag one row above the tail
  CHECK(!releaseRearmsFollow(true, 50, 81));     // a drag that ended mid-view

  // --- the position-based follow re-derivation (the 2026-11-25 live
  //     proof's fix: the STALE tail must not re-arm the follow).
  //
  // The re-derivation runs in the LIVE-PAINT path: between a click and the
  // next layout the content height (and with it the tail) is STALE. A stale
  // tail reads "at the bottom" -> the follow comes back -> the pin yanks
  // the view to the new end and the row the operator just expanded leaves
  // the screen. The sticky hold (set by the deliberate anchor) makes the
  // re-derivation make NO DECISION.
  {
    // No hold: the position decides (the legacy bottom-adjacent rule).
    const auto atTail = deriveFollow(false, 81, 81);
    CHECK(atTail.has_value());
    CHECK(atTail.value_or(false) == true);
    const auto oneAbove = deriveFollow(false, 80, 81);
    CHECK(oneAbove.has_value());
    CHECK(oneAbove.value_or(true) == true);
    const auto midView = deriveFollow(false, 50, 81);
    CHECK(midView.has_value());
    CHECK(midView.value_or(true) == false);
    const auto fits = deriveFollow(false, 0, 0);
    CHECK(fits.has_value());
    CHECK(fits.value_or(false) == true);

    // The HOLD IS A VETO: no decision at all (the follow keeps its value).
    CHECK(!deriveFollow(true, 81, 81).has_value());
    CHECK(!deriveFollow(true, 0, 81).has_value());
    // THE REGRESSION CASE: a STALE tail (0) with the offset at the stale
    // tail -> the old rule said "at the bottom" -> the follow came back.
    CHECK(!deriveFollow(true, 81, 0).has_value());
    CHECK(!deriveFollow(true, 0, 0).has_value());
  }

  if (failures) std::printf("viewport_geometry: %d failure(s)\n", failures);
  else std::printf("viewport_geometry: OK\n");
  return failures ? 1 : 0;
}

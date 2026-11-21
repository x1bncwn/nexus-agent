// ViewportGeometry: the transcript's scroll arithmetic — the pin target,
// the clamp, and the wheel.
//
// The arithmetic is PURE so it can be pinned without a terminal: the
// transcript's own tailOffset(), the scrollBy clamp, the drag clamp and
// the wheel must all agree on ONE target (the pin's +1 window), and the
// wheel must move the ACTIVE view (the focused lane's own offset).
#include <cstdio>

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

  if (failures) std::printf("viewport_geometry: %d failure(s)\n", failures);
  else std::printf("viewport_geometry: OK\n");
  return failures ? 1 : 0;
}

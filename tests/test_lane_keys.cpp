// LaneKeys: the view key map — the plain arrows belong to the input line,
// Alt+arrows own the lanes (the operator's ruling, 2026-11-20).
//
// The map is DATA (src/tui/lane_keys.h) so it can be pinned without a
// terminal: the app wires it into its registered keys, the test pins the
// table itself.
#include <cstdio>

#include "tui/lane_keys.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::ViewAction;
using nexus::mapViewKey;

int main() {
  // --- the plain arrows: the Input owns them -> None ----------------------
  CHECK(mapViewKey(1065, false, false, false) == ViewAction::None);
  CHECK(mapViewKey(1066, false, false, false) == ViewAction::None);
  CHECK(mapViewKey(1067, false, false, false) == ViewAction::None);
  CHECK(mapViewKey(1068, false, false, false) == ViewAction::None);
  CHECK(mapViewKey(1067, false, false, true) == ViewAction::None);
  CHECK(mapViewKey(1068, false, false, true) == ViewAction::None);

  // --- Alt+Up/Down: scroll the focused view (main or lane) ----------------
  CHECK(mapViewKey(1065, false, true, false) == ViewAction::ScrollUp);
  CHECK(mapViewKey(1066, false, true, false) == ViewAction::ScrollDown);
  CHECK(mapViewKey(1065, false, true, true) == ViewAction::ScrollUp);
  CHECK(mapViewKey(1066, false, true, true) == ViewAction::ScrollDown);

  // --- Alt+Left/Right: the sibling lanes; from the MAIN, Alt+Right opens
  //     the subagent picker ----------------------------------------------
  CHECK(mapViewKey(1068, false, true, true) == ViewAction::PrevLane);
  CHECK(mapViewKey(1068, false, true, false) == ViewAction::None);
  CHECK(mapViewKey(1067, false, true, true) == ViewAction::NextLane);
  CHECK(mapViewKey(1067, false, true, false) == ViewAction::OpenSubagentPicker);

  // --- Alt+PgUp/PgDn/Home/End ---------------------------------------------
  CHECK(mapViewKey(1001, false, true, false) == ViewAction::PageUp);
  CHECK(mapViewKey(1002, false, true, true) == ViewAction::PageDown);
  CHECK(mapViewKey(1003, false, true, false) == ViewAction::JumpTop);
  CHECK(mapViewKey(1004, false, true, true) == ViewAction::JumpBottom);

  // --- the plain page/home/end keys still scroll the focused view ---------
  CHECK(mapViewKey(1001, false, false, false) == ViewAction::PageUp);
  CHECK(mapViewKey(1002, false, false, true) == ViewAction::PageDown);
  CHECK(mapViewKey(1003, false, false, false) == ViewAction::JumpTop);
  CHECK(mapViewKey(1004, false, false, true) == ViewAction::JumpBottom);

  // --- Ctrl never reaches the view map ------------------------------------
  CHECK(mapViewKey(1065, true, false, false) == ViewAction::None);
  CHECK(mapViewKey(1004, true, true, false) == ViewAction::None);

  // --- an unknown key -> None ---------------------------------------------
  CHECK(mapViewKey('a', false, false, false) == ViewAction::None);
  CHECK(mapViewKey('a', false, true, true) == ViewAction::None);

  if (failures) std::printf("lane_keys: %d failure(s)\n", failures);
  else std::printf("lane_keys: OK\n");
  return failures ? 1 : 0;
}

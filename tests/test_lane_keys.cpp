// LaneKeys: the key maps — the VIEW map (opencode's scroll family) and
// the PLAIN ARROWS' map (the session keys, the input's caret, the prompt
// history).
//
// The maps are DATA (src/tui/lane_keys.h) so they can be pinned without
// a terminal: the app wires them into its registered keys, the tests pin
// the tables themselves.
//
// THE 2026-11-22 RULING: the key map is OPENCODE'S — not Alt+keys. The
// Alt arrow family is GONE (the plain arrows are the session keys now)
// and Ctrl+G is the first message (the interrupt stays on Esc alone).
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

using nexus::mapPlainArrow;
using nexus::mapSessionArrow;
using nexus::mapViewKey;
using nexus::PlainArrowAction;
using nexus::ViewAction;

int main() {
  // ======================= the VIEW map (the scroll family) =============
  // --- the plain page/home/end keys still scroll the focused view -------
  CHECK(mapViewKey(1001, false, false) == ViewAction::PageUp);
  CHECK(mapViewKey(1002, false, false) == ViewAction::PageDown);
  CHECK(mapViewKey(1003, false, false) == ViewAction::JumpTop);
  CHECK(mapViewKey(1004, false, false) == ViewAction::JumpBottom);

  // --- the ctrl+alt family (opencode's session.page/line/half.page) -----
  CHECK(mapViewKey('y', true, true) == ViewAction::LineUp);
  CHECK(mapViewKey('e', true, true) == ViewAction::LineDown);
  CHECK(mapViewKey('u', true, true) == ViewAction::HalfPageUp);
  CHECK(mapViewKey('d', true, true) == ViewAction::HalfPageDown);
  CHECK(mapViewKey('b', true, true) == ViewAction::PageUp);
  CHECK(mapViewKey('f', true, true) == ViewAction::PageDown);
  CHECK(mapViewKey('g', true, true) == ViewAction::JumpBottom);

  // --- ctrl+g is the FIRST message (opencode's session.first) -----------
  CHECK(mapViewKey('g', true, false) == ViewAction::JumpTop);
  // --- alt+home is the first message too ---------------------------------
  CHECK(mapViewKey(1003, false, true) == ViewAction::JumpTop);

  // --- the plain arrows are NOT view keys (the session map owns them) ----
  CHECK(mapViewKey(1065, false, false) == ViewAction::None);
  CHECK(mapViewKey(1066, false, false) == ViewAction::None);
  CHECK(mapViewKey(1067, false, false) == ViewAction::None);
  CHECK(mapViewKey(1068, false, false) == ViewAction::None);

  // --- THE ALT ARROW FAMILY IS GONE (opencode's keys, not Alt+keys) ------
  CHECK(mapViewKey(1065, false, true) == ViewAction::None);
  CHECK(mapViewKey(1066, false, true) == ViewAction::None);
  CHECK(mapViewKey(1067, false, true) == ViewAction::None);
  CHECK(mapViewKey(1068, false, true) == ViewAction::None);
  CHECK(mapViewKey(1001, false, true) == ViewAction::None);
  CHECK(mapViewKey(1002, false, true) == ViewAction::None);
  CHECK(mapViewKey(1004, false, true) == ViewAction::None);

  // --- an unknown key -> None --------------------------------------------
  CHECK(mapViewKey('a', false, false) == ViewAction::None);
  CHECK(mapViewKey('a', false, true) == ViewAction::None);
  CHECK(mapViewKey('a', true, true) == ViewAction::None);
  CHECK(mapViewKey('a', true, false) == ViewAction::None);

  // ======================= the SESSION map ===============================
  // --- from a LANE: up = the parent, down = the picker, left/right = the
  //     siblings ----------------------------------------------------------
  CHECK(mapSessionArrow(1065, true) == PlainArrowAction::ParentSession);
  CHECK(mapSessionArrow(1066, true) == PlainArrowAction::TogglePicker);
  CHECK(mapSessionArrow(1068, true) == PlainArrowAction::PrevLane);
  CHECK(mapSessionArrow(1067, true) == PlainArrowAction::NextLane);
  // --- from the MAIN: no parent, no siblings; down = the picker ---------
  CHECK(mapSessionArrow(1065, false) == PlainArrowAction::None);
  CHECK(mapSessionArrow(1066, false) == PlainArrowAction::TogglePicker);
  CHECK(mapSessionArrow(1068, false) == PlainArrowAction::None);
  CHECK(mapSessionArrow(1067, false) == PlainArrowAction::None);
  // --- an unknown key -> None --------------------------------------------
  CHECK(mapSessionArrow('a', true) == PlainArrowAction::None);
  CHECK(mapSessionArrow('a', false) == PlainArrowAction::None);

  // ======================= the PLAIN ARROWS' map ========================
  // --- an open PICKER owns the arrows (the input never sees them) -------
  CHECK(mapPlainArrow(1065, true, false, true) == PlainArrowAction::PickerUp);
  CHECK(mapPlainArrow(1066, true, false, true) == PlainArrowAction::PickerDown);
  CHECK(mapPlainArrow(1065, true, true, false) == PlainArrowAction::PickerUp);
  CHECK(mapPlainArrow(1067, true, true, false) == PlainArrowAction::None);

  // --- a focused LANE: the session keys ----------------------------------
  CHECK(mapPlainArrow(1065, false, true, false) ==
        PlainArrowAction::ParentSession);
  CHECK(mapPlainArrow(1066, false, true, false) ==
        PlainArrowAction::TogglePicker);
  CHECK(mapPlainArrow(1068, false, true, false) == PlainArrowAction::PrevLane);
  CHECK(mapPlainArrow(1067, false, true, false) == PlainArrowAction::NextLane);

  // --- the MAIN + the input can act: the caret's vertical movement ------
  CHECK(mapPlainArrow(1065, false, false, true) == PlainArrowAction::InputCaret);
  CHECK(mapPlainArrow(1066, false, false, true) == PlainArrowAction::InputCaret);
  // --- the MAIN + the input cannot act: the prompt history ---------------
  CHECK(mapPlainArrow(1065, false, false, false) ==
        PlainArrowAction::HistoryPrevious);
  CHECK(mapPlainArrow(1066, false, false, false) ==
        PlainArrowAction::HistoryNext);
  // --- the main's left/right belong to the input's caret (not registered) -
  CHECK(mapPlainArrow(1068, false, false, true) == PlainArrowAction::None);
  CHECK(mapPlainArrow(1067, false, false, true) == PlainArrowAction::None);
  // --- an unknown key -> None --------------------------------------------
  CHECK(mapPlainArrow('a', false, false, true) == PlainArrowAction::None);
  CHECK(mapPlainArrow('a', false, true, true) == PlainArrowAction::None);

  if (failures) std::printf("lane_keys: %d failure(s)\n", failures);
  else std::printf("lane_keys: OK\n");
  return failures ? 1 : 0;
}

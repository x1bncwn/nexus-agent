#ifndef NEXUS_TUI_LANE_KEYS_H
#define NEXUS_TUI_LANE_KEYS_H

namespace nexus {

/// What a key press means for the transcript view (the lane view's action
/// vocabulary). The map is DATA so it can be unit-pinned without a
/// terminal.
enum class ViewAction {
  None,
  ScrollUp,        ///< the focused view up N rows
  ScrollDown,
  PageUp,
  PageDown,
  JumpTop,
  JumpBottom,      ///< pin to the bottom (re-arms the follow)
  PrevLane,        ///< the previous sibling lane
  NextLane,        ///< the next sibling lane
  OpenSubagentPicker,
};

/// The key map: (key code, ctrl, alt, a lane is focused) -> the action.
///
/// `key` is nexustui's code (1065 up, 1066 down, 1067 right, 1068 left,
/// 1001 page-up, 1002 page-down, 1003 home, 1004 end).
///
/// The operator's ruling (2026-11-20): the PLAIN arrows belong to the input
/// line (they return `None` — the `Input` moves its caret with them), and
/// the ALT+arrows own the lanes. From the main, Alt+Right opens the
/// subagent picker; from a lane, Alt+Left/Right walk the siblings. Ctrl
/// never reaches the view map (the app owns those bindings).
inline ViewAction mapViewKey(int key, bool ctrl, bool alt, bool laneFocused) {
  if (ctrl) return ViewAction::None;
  if (alt) {
    switch (key) {
      case 1065: return ViewAction::ScrollUp;
      case 1066: return ViewAction::ScrollDown;
      case 1067:
        return laneFocused ? ViewAction::NextLane : ViewAction::OpenSubagentPicker;
      case 1068:
        return laneFocused ? ViewAction::PrevLane : ViewAction::None;
      case 1001: return ViewAction::PageUp;
      case 1002: return ViewAction::PageDown;
      case 1003: return ViewAction::JumpTop;
      case 1004: return ViewAction::JumpBottom;
      default: return ViewAction::None;
    }
  }
  switch (key) {
    case 1001: return ViewAction::PageUp;
    case 1002: return ViewAction::PageDown;
    case 1003: return ViewAction::JumpTop;
    case 1004: return ViewAction::JumpBottom;
    default: return ViewAction::None;  // the plain arrows -> the Input
  }
}

}  // namespace nexus

#endif  // NEXUS_TUI_LANE_KEYS_H

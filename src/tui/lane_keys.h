#ifndef NEXUS_TUI_LANE_KEYS_H
#define NEXUS_TUI_LANE_KEYS_H

namespace nexus {

/// What a key press means for the transcript view (the lane view's action
/// vocabulary). The map is DATA so it can be unit-pinned without a
/// terminal.
enum class ViewAction {
  None,
  LineUp,         ///< the focused view one line up
  LineDown,
  HalfPageUp,     ///< the focused view half a page up
  HalfPageDown,
  PageUp,
  PageDown,
  JumpTop,        ///< the focused view's top (breaks its follow)
  JumpBottom,     ///< pin to the bottom (re-arms the follow)
};

/// The key map: (key code, ctrl, alt) -> the action.
///
/// `key` is nexustui's code (1065 up, 1066 down, 1067 right, 1068 left,
/// 1001 page-up, 1002 page-down, 1003 home, 1004 end) or an ASCII letter
/// for the ctrl+alt family.
///
/// THE MAP IS opencode's (the operator's 2026-11-22 ruling ✓ — "WE SAID
/// OPENCODE KEYS NOT ALT+KEYS" ✓): the plain pageup/pagedown/home/end ✓
/// plus the ctrl+alt family ✓ — `y`/`e` a line ✓, `u`/`d` a half page ✓,
/// `b`/`f` a page ✓, `g` the last message ✓ — plus `alt+home` (the first
/// message ✓). `ctrl+g` is the FIRST message ✓ (opencode's
/// `session.first` ✓ — the interrupt stays on `Esc` alone ✓).
///
/// THE ALT ARROW FAMILY IS GONE ✓ (`Alt+←/→/↑/↓/PgUp/PgDn/End` ✓) —
/// the plain arrows are the session keys now ✓ (see `mapPlainArrow` ✓).
/// (`Alt+Home` is NOT a lane key: it is the view map's "first message" ✓ —
/// see `mapViewKey` ✓.)
inline ViewAction mapViewKey(int key, bool ctrl, bool alt) {
  if (ctrl && alt) {
    switch (key) {
      case 'y': return ViewAction::LineUp;      // session.line.up
      case 'e': return ViewAction::LineDown;    // session.line.down
      case 'u': return ViewAction::HalfPageUp;  // session.half.page.up
      case 'd': return ViewAction::HalfPageDown;
      case 'b': return ViewAction::PageUp;      // session.page.up
      case 'f': return ViewAction::PageDown;    // session.page.down
      case 'g': return ViewAction::JumpBottom;  // session.last
      default: return ViewAction::None;
    }
  }
  if (ctrl) {
    // session.first — opencode binds ctrl+g to the FIRST message ✓ (the
    // interrupt is Esc alone ✓).
    if (key == 'g') return ViewAction::JumpTop;
    return ViewAction::None;
  }
  if (alt) {
    // session.first — the alt+home form ✓.
    if (key == 1003) return ViewAction::JumpTop;
    return ViewAction::None;
  }
  switch (key) {
    case 1001: return ViewAction::PageUp;
    case 1002: return ViewAction::PageDown;
    case 1003: return ViewAction::JumpTop;
    case 1004: return ViewAction::JumpBottom;
    default: return ViewAction::None;  // the plain arrows -> the session map
  }
}

/// What a PLAIN ARROW means (the session keys — opencode's ✓).
///
/// The vocabulary covers the four contexts the arrows live in ✓ (the
/// design's D6 ✓): the open picker ✓, the focused lane ✓, the main's
/// input ✓ and the main's prompt history ✓.
enum class PlainArrowAction {
  None,
  PickerUp,        ///< the open picker owns the arrow (the selection)
  PickerDown,
  InputCaret,      ///< the input's caret (the vertical movement)
  HistoryPrevious, ///< the prompt history (older — the up arrow)
  HistoryNext,     ///< the prompt history (newer — the down arrow)
  ParentSession,   ///< the parent session (from a lane — the up arrow)
  TogglePicker,    ///< the subagent picker (the down arrow)
  PrevLane,        ///< the previous sibling lane (the left arrow)
  NextLane,        ///< the next sibling lane (the right arrow)
};

/// The SESSION keys: the arrows that act on the SESSION (opencode's
/// `session.parent` / `session.child.*` ✓).
///
/// @param key the arrow's code (1065 up, 1066 down, 1067 right, 1068 left).
/// @param laneFocused is a child lane focused? (the main has no parent ✓
///        and no siblings ✓).
/// @return the action ✓ (`None` when the key is not a session key ✓).
inline PlainArrowAction mapSessionArrow(int key, bool laneFocused) {
  switch (key) {
    case 1065:  // up
      return laneFocused ? PlainArrowAction::ParentSession
                         : PlainArrowAction::None;
    case 1066:  // down
      return PlainArrowAction::TogglePicker;
    case 1067:  // right
      return laneFocused ? PlainArrowAction::NextLane : PlainArrowAction::None;
    case 1068:  // left
      return laneFocused ? PlainArrowAction::PrevLane : PlainArrowAction::None;
    default:
      return PlainArrowAction::None;
  }
}

/// The PLAIN ARROWS' owner (the 2026-11-22 ruling: opencode's keys ✓).
///
/// THE ORDER (opencode's "one owner, one move" ✓):
///   1. an open PICKER owns the arrows ✓ (the modal's selection ✓ —
///      the input never sees them ✓);
///   2. a focused LANE owns them ✓ (the session keys ✓ — the lane's
///      composer is read-only ✓);
///   3. the MAIN owns them ✓ — the input's caret when the input can act
///      ✓ (the vertical movement ✓), the prompt history when the caret
///      cannot move ✓ (the recall ✓ — the caret's refusal falls through
///      to the history ✓, and the history's refusal falls through to the
///      session key ✓ — see the dispatcher in src/main.cpp ✓).
///
/// @param key the arrow's code (1065 up, 1066 down, 1067 right, 1068 left).
/// @param pickerOpen is a picker open?
/// @param laneFocused is a child lane focused?
/// @param inputCanAct can the input act (editable AND focused)?
/// @return the action ✓.
inline PlainArrowAction mapPlainArrow(int key, bool pickerOpen,
                                      bool laneFocused, bool inputCanAct) {
  if (pickerOpen) {
    if (key == 1065) return PlainArrowAction::PickerUp;
    if (key == 1066) return PlainArrowAction::PickerDown;
    return PlainArrowAction::None;  // the picker's other keys are its own
  }
  if (laneFocused) return mapSessionArrow(key, true);
  if (key == 1065)  // up
    return inputCanAct ? PlainArrowAction::InputCaret
                        : PlainArrowAction::HistoryPrevious;
  if (key == 1066)  // down
    return inputCanAct ? PlainArrowAction::InputCaret
                        : PlainArrowAction::HistoryNext;
  // The main's left/right belong to the input's caret (they are NOT
  // registered by the app in the main ✓).
  return PlainArrowAction::None;
}

}  // namespace nexus

#endif  // NEXUS_TUI_LANE_KEYS_H

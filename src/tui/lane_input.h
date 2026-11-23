#ifndef NEXUS_TUI_LANE_INPUT_H
#define NEXUS_TUI_LANE_INPUT_H

/// \file lane_input.h
/// The input line's MODE in the focused view (the operator's 2026-11-22
/// ruling: the input line is READ-ONLY while a child lane is focused — we
/// cannot prompt a subagent directly).
///
/// The decisions are PURE so they can be pinned without a terminal: the
/// mode, the placeholder, and the parent's draft (stashed when a lane
/// takes the focus, restored when the parent comes back — the draft is
/// NEVER lost).

#include <string>

namespace nexus {

/// What the input line may do in the current view.
enum class InputMode {
  /// The main view: the operator may type and submit.
  Editable,
  /// A child lane is focused: the line is a NOTICE, not a composer.
  ReadOnly,
};

/// The mode for the focused view.
///
/// The rule: a focused child lane is READ-ONLY (the lane shows the
/// child's activity; it cannot receive a prompt), everything else is
/// editable. Pure — the caller passes the focus state.
inline InputMode inputModeFor(bool laneFocused) {
  return laneFocused ? InputMode::ReadOnly : InputMode::Editable;
}

/// The input line's placeholder for a mode.
///
/// The editable placeholder is the app's own (" Message the agent…"); the
/// read-only one says the lane cannot be prompted and how to leave
/// (" child lane is read-only — Esc to return "). Pure — the strings live
/// here so the widget and the test agree on them.
inline const char* inputPlaceholder(InputMode mode) {
  return mode == InputMode::ReadOnly
             ? " child lane is read-only — Esc to return "
             : " Message the agent…";
}

/// The parent's draft, carried across a focus change.
///
/// The parent's half-typed prompt is stashed when a lane takes the focus
/// (the lane's line shows ITS notice, not the parent's text) and restored
/// when the parent comes back. The draft is NEVER lost: `stash` always
/// keeps the latest text, and `clear` is the explicit forget (used after
/// a restore).
///
/// Pure — no terminal, no widget.
class InputDraft {
 public:
  /// Remember `current` as the parent's draft (the latest one wins).
  void stash(const std::string& current) { saved_ = current; }

  /// The stashed draft (empty when nothing is stashed).
  const std::string& saved() const { return saved_; }

  /// Forget the draft (after it has been restored).
  void clear() { saved_.clear(); }

 private:
  std::string saved_;
};

}  // namespace nexus

#endif  // NEXUS_TUI_LANE_INPUT_H

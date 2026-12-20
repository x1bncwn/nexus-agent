// The picker's ONE-SHOT activation state (the pure state machine).
//
// TWO rules, ONE gate:
//   1. the GHOST Enter — a picker opened synchronously from inside the
//      Enter-key handler (/theme, /sessions) has the SAME Enter keypress
//      still in flight; the arm drops exactly that one Enter;
//   2. the ACTIVATION claim — the action fires EXACTLY ONCE per open:
//      nexustui dispatches the Enter key TWICE (the app's registered key
//      first, then the focused row's own activate path), so the second
//      pass must be refused.
//
// THE GATE LIVES HERE, NOT IN THE CALLERS (the 2026-12-03 audit): the
// ghost Enter is consumed by the WRAPPER — the only place the action
// actually fires — because in the fork the focused row's Button consumes
// the Enter (its on_event returns true), so the dialog's own on_event
// never runs for that keypress. A ghost check in the dialog was a check
// in a path that never runs first: the first row was applied instantly.
//
// No TUI, no terminal — the state is pure.

#ifndef NEXUS_TUI_PICKER_ACTIVATION_H
#define NEXUS_TUI_PICKER_ACTIVATION_H

#include <functional>
#include <memory>

namespace nexus {

/// The picker's one-shot activation state (the pure slice).
///
/// Lifetime: one instance per PICKER OPENING ✓ (the dialog owns it ✓ —
/// a new opening starts with a fresh state ✓).
class PickerActivation {
 public:
  /// Arm the GHOST Enter (the picker was opened from inside the Enter-key
  /// handler ✓ — the Enter that opened it is still in flight ✓).
  void armGhostEnter() { ghost_armed_ = true; }

  /// THE GATE: may this dispatch run the action?
  ///
  /// * the GHOST Enter (armed ✓) is DROPPED here ✓ — it is the Enter that
  ///   opened the picker, and the action must not run on it ✓. The drop
  ///   does NOT burn the claim ✓: the operator's NEXT Enter is the
  ///   deliberate one ✓ and must still pick ✓;
  /// * otherwise the action runs AT MOST ONCE per opening ✓ (the claim ✓
  ///   refuses the duplicate dispatch ✓ — the registered key and the
  ///   focused row's activate path both see the same Enter ✓).
  ///
  /// @return true when the caller owns the activation ✓ (run the action
  ///         ✓); false when the Enter was the ghost ✓ or the activation
  ///         was already claimed ✓ (drop it ✓).
  bool allowAction() {
    if (ghost_armed_) {  // the ghost Enter ✓ — dropped, claim untouched ✓
      ghost_armed_ = false;
      return false;
    }
    if (activated_) return false;  // the duplicate dispatch ✓
    activated_ = true;
    return true;
  }

  /// The ONE-SHOT wrapper factory — the production gate, in ONE place ✓.
  ///
  /// The state is captured BY VALUE (a shared_ptr ✓) so a late callback
  /// never touches a dead dialog ✓. The wrapper is the ONLY place that
  /// decides whether an action may run ✓ — every dispatch path (the app's
  /// registered Enter key ✓, the focused row's own activate path ✓, the
  /// dialog's own event path ✓, a mouse click ✓) goes through it ✓.
  ///
  /// @param state the shared activation state ✓ (the dialog owns it ✓).
  /// @param action the raw action ✓.
  /// @return the wrapped action ✓ (the same action, gated ✓).
  static std::function<void()> wrap(
      const std::shared_ptr<PickerActivation>& state,
      std::function<void()> action) {
    if (!state) return []() {};
    return [state, action]() {
      if (!state->allowAction()) return;  // the ghost or the duplicate ✓
      if (action) action();
    };
  }

 private:
  bool ghost_armed_ = false;  ///< a ghost Enter is waiting to be dropped
  bool activated_ = false;     ///< the action already ran (the one-shot ✓)
};

}  // namespace nexus

#endif  // NEXUS_TUI_PICKER_ACTIVATION_H

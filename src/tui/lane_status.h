// The status bar's LANE SEGMENT (the pure decision).
//
// TWO shapes (the pure decision):
//   1. the VIEWING marker — a child lane is focused: the segment names
//      the lane and the key that returns to the parent;
//   2. the PICKER's AFFORDANCE — lanes exist: the segment advertises the
//      down-arrow picker.
//
// THE REGRESSION (the 2026-12-02 finding): the old shape counted only the
// RUNNING children, so the "↓ N subagents" hint — the only thing that
// teaches the picker key — VANISHED when the children settled, even
// though the lanes are never freed and stay navigable. The count is
// EVERY lane (live AND settled).
//
// The strings carry the bar's spacing: a LEADING space (off the separator)
// and a TRAILING space (the right inset — one cell, like the hint forms —
// src/tui/status_fit.h).
//
// No TUI, no terminal — the decision is pure.

#ifndef NEXUS_TUI_LANE_STATUS_H
#define NEXUS_TUI_LANE_STATUS_H

#include <string>

namespace nexus {
namespace tui {

/// What the status bar's lane segment says.
enum class LaneStatusKind {
  None,       ///< nothing to say (no lanes, no focus)
  Viewing,    ///< a child lane is focused ("viewing <label>")
  PickerHint, ///< lanes exist ("↓ N subagents")
};

/// The lane segment's decision (the pure slice).
struct LaneStatus {
  LaneStatusKind kind = LaneStatusKind::None;
  std::string label;   ///< the focused lane's label (the Viewing shape)
  int laneCount = 0;   ///< how many lanes exist (the PickerHint shape)
};

/// Decide the lane segment (the pure decision layer).
///
/// @param laneFocused is a child lane focused? (the Viewing shape wins ✓)
/// @param label the focused lane's label (its description, or the id ✓).
/// @param running how many lanes are STILL RUNNING (informational only —
///        the affordance counts EVERY lane ✓).
/// @param settled how many lanes have SETTLED (the rest of the total ✓).
/// @return the segment's decision ✓.
inline LaneStatus laneStatus(bool laneFocused, const std::string& label,
                             int running, int settled) {
  LaneStatus out;
  if (laneFocused) {
    out.kind = LaneStatusKind::Viewing;
    out.label = label;
    out.laneCount = running + settled;
    return out;
  }
  const int total = running + settled;
  if (total <= 0) return out;  // None
  out.kind = LaneStatusKind::PickerHint;
  out.laneCount = total;
  return out;
}

/// The lane segment's TEXT (the exact strings the bar paints).
///
/// @param s the decision from laneStatus().
/// @return the text (empty for the None shape ✓).
inline std::string laneStatusText(const LaneStatus& s) {
  switch (s.kind) {
    case LaneStatusKind::Viewing:
      return " · viewing " + s.label + " — ↑ to return ";
    case LaneStatusKind::PickerHint:
      return " ↓ " + std::to_string(s.laneCount) + " subagents ";
    case LaneStatusKind::None:
    default:
      return std::string();
  }
}

}  // namespace tui
}  // namespace nexus

#endif  // NEXUS_TUI_LANE_STATUS_H

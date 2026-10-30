#ifndef NEXUS_LANE_NAV_H
#define NEXUS_LANE_NAV_H

/// Lane navigation (the 2026-10-26 subagent plan, Task 4): the PURE part
/// of the per-child transcript navigation — which lane the picker walks
/// next and in what order the lanes appear.
///
/// Contract: header-only, stateless, no I/O. The UI owns the lanes (their
/// buffers, scroll offsets, widgets); this header only decides the ORDER
/// and the focus movement, so the rules are unit-testable without a
/// terminal.

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace nexus {

/// One child lane's navigation state (the pure slice of a lane — the UI
/// keeps the buffer and the widgets beside it).
struct LaneInfo {
  std::string session;      ///< the child session id ("<parent>-sub-<seq>")
  std::string description;  ///< the delegated task's description
  bool settled = false;     ///< true once the child settled
};

/// The cycle order: LIVE lanes first, settled lanes after; inside each
/// group the session id ascending (stable — the picker never reshuffles
/// under the operator's cursor as children settle).
///
/// The MAIN transcript is NOT part of this list: it is cycle index 0 of
/// the UI's cycle (see cycleLane), ahead of every lane.
inline std::vector<std::size_t> laneCycleOrder(
    const std::vector<LaneInfo>& lanes) {
  std::vector<std::size_t> order(lanes.size());
  for (std::size_t i = 0; i < lanes.size(); ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(),
                   [&lanes](std::size_t a, std::size_t b) {
                     if (lanes[a].settled != lanes[b].settled)
                       return !lanes[a].settled;  // live first
                     return lanes[a].session < lanes[b].session;
                   });
  return order;
}

/// Move the focus within the cycle. `cycleSize` counts the MAIN
/// transcript plus the lanes (1 when there are no children).
/// `current` is the cycle index (0 = main); `dir` is +1 (down) or -1
/// (up).
///
/// CLAMPED at both ends, never wraps: up at the main stays on the main
/// (the operator's "up at the top returns to the parent" ruling) and
/// down at the last lane stays there. An out-of-range `current` clamps
/// into the cycle FIRST and then moves (the UI never passes one — the
/// focus index always tracks the cycle).
inline int cycleLane(int cycleSize, int current, int dir) {
  if (cycleSize <= 0) return 0;
  if (current < 0) current = 0;
  if (current >= cycleSize) current = cycleSize - 1;
  int next = current + (dir > 0 ? 1 : (dir < 0 ? -1 : 0));
  if (next < 0) next = 0;
  if (next >= cycleSize) next = cycleSize - 1;
  return next;
}

}  // namespace nexus

#endif  // NEXUS_LANE_NAV_H

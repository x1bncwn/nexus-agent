// The status bar's LANE SEGMENT (src/tui/lane_status.h).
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
// No TUI, no terminal — the decision is pure.
#include <cstdio>
#include <string>
#include <vector>

#include "tui/lane_nav.h"
#include "tui/lane_status.h"

using nexus::tui::laneStatus;
using nexus::tui::laneStatusText;
using nexus::tui::LaneStatusKind;

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  // --- no lanes and no focus: the slot is empty ------------------------
  {
    const auto s = laneStatus(false, "", 0, 0);
    CHECK(s.kind == LaneStatusKind::None);
    CHECK(laneStatusText(s).empty());
  }

  // --- a focused lane: the marker names it -----------------------------
  {
    const auto s = laneStatus(true, "alpha", 2, 0);
    CHECK(s.kind == LaneStatusKind::Viewing);
    CHECK(s.label == "alpha");
    CHECK(laneStatusText(s) == " · viewing alpha — ↑ to return ");
  }

  // --- lanes exist: the picker's affordance ----------------------------
  {
    const auto s = laneStatus(false, "", 2, 0);
    CHECK(s.kind == LaneStatusKind::PickerHint);
    CHECK(s.laneCount == 2);
    CHECK(laneStatusText(s) == " ↓ 2 subagents ");
  }

  // --- THE REGRESSION: the affordance PERSISTS after the children
  //     settle (0 running, 2 settled -> the hint must still teach the
  //     key, and the count is every lane) -------------------------------
  {
    const auto settledOnly = laneStatus(false, "", 0, 2);
    CHECK(settledOnly.kind == LaneStatusKind::PickerHint);
    CHECK(settledOnly.laneCount == 2);
    CHECK(laneStatusText(settledOnly) == " ↓ 2 subagents ");
    // The same lanes, still running, read the same way (the count does
    // not flap as the children settle).
    const auto running = laneStatus(false, "", 2, 0);
    CHECK(laneStatusText(running) == laneStatusText(settledOnly));
  }

  // --- the focus WINS over the affordance ------------------------------
  {
    const auto s = laneStatus(true, "beta", 3, 1);
    CHECK(s.kind == LaneStatusKind::Viewing);
    CHECK(s.label == "beta");
    CHECK(laneStatusText(s) == " · viewing beta — ↑ to return ");
  }

  // --- a single lane still advertises the picker -----------------------
  {
    const auto s = laneStatus(false, "", 0, 1);
    CHECK(s.kind == LaneStatusKind::PickerHint);
    CHECK(s.laneCount == 1);
    CHECK(laneStatusText(s) == " ↓ 1 subagents ");
  }

  // --- the COUNT and the ORDER are the SAME lane set (the 2026-12-03
  //     audit, P4): lane_status.h counts running + settled, and
  //     lane_nav.h's laneCycleOrder sorts the SAME lanes (live first,
  //     settled after). The affordance's number must therefore equal
  //     the picker's list size — the two headers were coupled only
  //     implicitly, so nothing pinned the relationship. --------------
  {
    // A MIXED lane set: three live, two settled.
    std::vector<nexus::LaneInfo> lanes = {
        {"s-1-sub-3", "live three", false},
        {"s-1-sub-1", "live one", false},
        {"s-1-sub-5", "settled two", true},
        {"s-1-sub-2", "live two", false},
        {"s-1-sub-4", "settled one", true},
    };
    const int running = 3, settled = 2;

    const auto s = laneStatus(false, "", running, settled);
    CHECK(s.kind == LaneStatusKind::PickerHint);
    CHECK(s.laneCount == running + settled);

    const auto order = nexus::laneCycleOrder(lanes);
    // The coupling: the affordance's count IS the picker's list size.
    CHECK(s.laneCount == (int)order.size());
    // The order itself covers every lane exactly once (no lane lost,
    // none duplicated) — the picker's list and the count see the same
    // set.
    CHECK(order.size() == lanes.size());
    std::vector<int> seen(lanes.size(), 0);
    for (std::size_t idx : order) {
      CHECK(idx < lanes.size());
      if (idx < lanes.size()) ++seen[idx];
    }
    for (int n : seen) CHECK(n == 1);
    // And the order is LIVE FIRST, settled after (the picker's shape).
    for (std::size_t i = 1; i < order.size(); ++i)
      CHECK(!(lanes[order[i - 1]].settled && !lanes[order[i]].settled));
  }

  if (failures == 0) std::printf("lane_status: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

// Lane navigation (the 2026-10-26 plan, Task 4): the PURE cycle logic —
// which lane comes next, and in what order the picker walks them.
//
// Pure logic only (no TUI, no network): the header under test carries no
// state and does no I/O.
#include "tui/lane_nav.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using nexus::LaneInfo;
using nexus::cycleLane;
using nexus::laneCycleOrder;

int main() {
  // ---- laneCycleOrder: LIVE lanes first, settled after -------------------
  {
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-2", "settled one", true},
        {"s-1-sub-1", "live one", false},
        {"s-1-sub-3", "settled two", true},
        {"s-1-sub-0", "live two", false},
    };
    auto order = laneCycleOrder(lanes);
    assert(order.size() == 4);
    // Live lanes first, session-id ascending inside the group.
    assert(lanes[order[0]].session == "s-1-sub-0");
    assert(lanes[order[1]].session == "s-1-sub-1");
    // Settled lanes after, session-id ascending inside the group.
    assert(lanes[order[2]].session == "s-1-sub-2");
    assert(lanes[order[3]].session == "s-1-sub-3");
  }
  {
    // Empty input -> empty order (no children yet).
    std::vector<LaneInfo> lanes;
    assert(laneCycleOrder(lanes).empty());
  }
  {
    // All settled -> the plain session-id order.
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-1", "b", true},
        {"s-1-sub-0", "a", true},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-1-sub-0");
    assert(lanes[order[1]].session == "s-1-sub-1");
  }
  {
    // All live -> the plain session-id order.
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-1", "b", false},
        {"s-1-sub-0", "a", false},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-1-sub-0");
    assert(lanes[order[1]].session == "s-1-sub-1");
  }

  // ---- cycleLane: clamped movement over [main, lanes...] -----------------
  {
    // cycleSize 3 = main + two lanes.
    assert(cycleLane(3, 0, +1) == 1);   // main -> first lane
    assert(cycleLane(3, 1, +1) == 2);   // lane 1 -> lane 2
    assert(cycleLane(3, 2, +1) == 2);   // down at the end stays
    assert(cycleLane(3, 2, -1) == 1);   // lane 2 -> lane 1
    assert(cycleLane(3, 1, -1) == 0);   // lane 1 -> main
    assert(cycleLane(3, 0, -1) == 0);   // up at the top stays on main
  }
  {
    // No lanes: the cycle is the main transcript alone.
    assert(cycleLane(1, 0, +1) == 0);
    assert(cycleLane(1, 0, -1) == 0);
  }
  {
    // A zero direction is a no-op (defensive: the caller always passes
    // +1/-1).
    assert(cycleLane(4, 2, 0) == 2);
  }
  {
    // Out-of-range current clamps into the cycle and THEN moves.
    assert(cycleLane(3, 9, -1) == 1);
    assert(cycleLane(3, -5, +1) == 1);
  }

  std::printf("test_lane_nav: all assertions passed\n");
  return 0;
}

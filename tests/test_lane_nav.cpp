// Lane navigation (the 2026-10-26 plan, Task 4; the 2026-12-01 natural
// order): the PURE lane logic — which sibling comes next, and in what
// order the picker lists them.
//
// Pure logic only (no TUI, no network): the header under test carries no
// state and does no I/O.
#include "tui/lane_nav.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using nexus::LaneInfo;
using nexus::laneCycleOrder;
using nexus::naturalLess;
using nexus::siblingStep;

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
    // Live lanes first, natural session-id order inside the group.
    assert(lanes[order[0]].session == "s-1-sub-0");
    assert(lanes[order[1]].session == "s-1-sub-1");
    // Settled lanes after, natural session-id order inside the group.
    assert(lanes[order[2]].session == "s-1-sub-2");
    assert(lanes[order[3]].session == "s-1-sub-3");
  }
  {
    // Empty input -> empty order (no children yet).
    std::vector<LaneInfo> lanes;
    assert(laneCycleOrder(lanes).empty());
  }
  {
    // All settled -> the natural session-id order.
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-1", "b", true},
        {"s-1-sub-0", "a", true},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-1-sub-0");
    assert(lanes[order[1]].session == "s-1-sub-1");
  }
  {
    // All live -> the natural session-id order.
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-1", "b", false},
        {"s-1-sub-0", "a", false},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-1-sub-0");
    assert(lanes[order[1]].session == "s-1-sub-1");
  }
  {
    // NATURAL ORDER inside a group (the 2026-12-01 finding): the session
    // ids differ only in the child sequence, so a LEXICOGRAPHIC compare
    // puts "sub-10" before "sub-2" ✓ — the picker then lists the
    // children out of sequence once a session has ten of them ✓.
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-10", "ten", false},
        {"s-1-sub-2", "two", false},
        {"s-1-sub-1", "one", false},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-1-sub-1");
    assert(lanes[order[1]].session == "s-1-sub-2");
    assert(lanes[order[2]].session == "s-1-sub-10");
  }
  {
    // The natural compare ignores the shared PREFIX: only the differing
    // tail decides (the ids share "<parent>-sub-" ✓).
    std::vector<LaneInfo> lanes = {
        {"s-20261201-170619-sub-9", "nine", false},
        {"s-20261201-170619-sub-11", "eleven", false},
        {"s-20261201-170619-sub-10", "ten", false},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-20261201-170619-sub-9");
    assert(lanes[order[1]].session == "s-20261201-170619-sub-10");
    assert(lanes[order[2]].session == "s-20261201-170619-sub-11");
  }
  {
    // The natural compare handles a MIXED width: the non-digit chunks
    // compare as text ✓ and the digit chunks numerically ✓.
    std::vector<LaneInfo> lanes = {
        {"s-1-sub-2b", "b", false},
        {"s-1-sub-2a", "a", false},
        {"s-1-sub-10", "ten", false},
    };
    auto order = laneCycleOrder(lanes);
    assert(lanes[order[0]].session == "s-1-sub-2a");
    assert(lanes[order[1]].session == "s-1-sub-2b");
    assert(lanes[order[2]].session == "s-1-sub-10");
  }

  // ---- naturalLess: the digit-run compare (the ordering's core) ---------
  {
    // A digit run compares by VALUE, not by width.
    assert(naturalLess("s-1-sub-2", "s-1-sub-10"));
    assert(!naturalLess("s-1-sub-10", "s-1-sub-2"));
    // Leading zeros do not change a run's value.
    assert(!naturalLess("s-1-sub-07", "s-1-sub-7"));
    assert(!naturalLess("s-1-sub-7", "s-1-sub-07"));
    // A shorter id that prefixes the other sorts first.
    assert(naturalLess("s-1-sub-2", "s-1-sub-2a"));
    assert(!naturalLess("s-1-sub-2a", "s-1-sub-2"));
  }

  // ---- siblingStep: the LIVE sibling walk (the wrapped movement) -------
  //
  // The live walk (main.cpp's cycleSibling) moves among the LANES ONLY
  // (the main is not in the sibling list — the picker and Esc own the main
  // transition) and it WRAPS: the last lane's next is the first lane.
  {
    // Two lanes: alpha (0), beta (1).
    assert(siblingStep(2, 0, +1) == 1);   // alpha -> beta
    assert(siblingStep(2, 1, +1) == 0);   // beta -> alpha (WRAPS)
    assert(siblingStep(2, 1, -1) == 0);   // beta -> alpha
    assert(siblingStep(2, 0, -1) == 1);   // alpha -> beta (WRAPS)
  }
  {
    // No lanes: the walk has nowhere to go.
    assert(siblingStep(0, -1, +1) == -1);
    assert(siblingStep(0, -1, -1) == -1);
    assert(siblingStep(1, 0, +1) == 0);   // the single lane stays
    assert(siblingStep(1, 0, -1) == 0);
  }
  {
    // A focus that is NOT in the list (-1 — the main, or a lane that just
    // vanished): the walk enters the list from the near end.
    assert(siblingStep(3, -1, +1) == 0);  // the first lane
    assert(siblingStep(3, -1, -1) == 2);  // the last lane
  }
  {
    // A zero direction is a no-op — even with NO current lane (it must
    // not be treated as "enter the list").
    assert(siblingStep(3, 1, 0) == 1);
    assert(siblingStep(3, -1, 0) == -1);
  }
  {
    // An out-of-range POSITIVE current enters from the near end too
    // (defensive: the UI never passes one).
    assert(siblingStep(3, 9, +1) == 0);
    assert(siblingStep(3, 9, -1) == 2);
  }

  std::printf("test_lane_nav: all assertions passed\n");
  return 0;
}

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
#include <cctype>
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

/// NATURAL order for the session ids (the 2026-12-01 finding): the child
/// ids differ only in their SEQUENCE, so a lexicographic compare sorts
/// "sub-10" before "sub-2" ✓ — the picker then lists the children out of
/// sequence once a session has ten of them ✓.
///
/// The compare walks both ids in chunks: a run of DIGITS compares
/// NUMERICALLY ✓ (the leading zeros are ignored ✓ — "sub-07" == "sub-7"
/// ✓) and every other chunk compares as text ✓ (byte order ✓ — the
/// chunks are ASCII ids ✓).
///
/// The compare is a strict weak ordering ✓ (the digit runs compare by
/// their numeric VALUE ✓ — the leading zeros do not break the
/// transitivity ✓ because the shorter run's value is the prefix's value
/// ✓ — so std::stable_sort's contract holds ✓).
///
/// @param a the first session id.
/// @param b the second session id.
/// @return true when `a` sorts BEFORE `b` ✓.
inline bool naturalLess(const std::string& a, const std::string& b) {
  std::size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    const bool da = std::isdigit(static_cast<unsigned char>(a[i])) != 0;
    const bool db = std::isdigit(static_cast<unsigned char>(b[j])) != 0;
    if (da && db) {
      // A digit run vs a digit run: compare the NUMERIC values ✓.
      std::size_t ai = i, bj = j;
      while (ai < a.size() &&
             std::isdigit(static_cast<unsigned char>(a[ai])) != 0) ++ai;
      while (bj < b.size() &&
             std::isdigit(static_cast<unsigned char>(b[bj])) != 0) ++bj;
      // Strip the leading zeros (the run's value is unchanged ✓).
      std::size_t as = i, bs = j;
      while (as < ai - 1 && a[as] == '0') ++as;
      while (bs < bj - 1 && b[bs] == '0') ++bs;
      const std::size_t alen = ai - as, blen = bj - bs;
      if (alen != blen) return alen < blen;  // more digits -> the bigger value
      if (a.compare(as, alen, b, bs, blen) != 0)
        return a.compare(as, alen, b, bs, blen) < 0;
      i = ai;
      j = bj;
      continue;
    }
    if (a[i] != b[j]) return static_cast<unsigned char>(a[i]) <
                        static_cast<unsigned char>(b[j]);
    ++i;
    ++j;
  }
  // One id ran out: the shorter one is the prefix -> it sorts first ✓
  // (unless the remainder is a digit run vs nothing ✓ — same rule ✓).
  return (a.size() - i) < (b.size() - j);
}

/// The lane order (the picker's list and the sibling walk's order): LIVE
/// lanes first, settled lanes after; inside each group the session id in
/// NATURAL order (sub-1, sub-2, ..., sub-10 ✓ — the sequence order the
/// children were launched in ✓).
///
/// A SETTLING lane DOES move (the live group -> the settled group ✓) —
/// the order is the picker's list, not a frozen snapshot ✓: the operator
/// re-opens the picker and sees the settled children after the live ones
/// ✓.
inline std::vector<std::size_t> laneCycleOrder(
    const std::vector<LaneInfo>& lanes) {
  std::vector<std::size_t> order(lanes.size());
  for (std::size_t i = 0; i < lanes.size(); ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(),
                   [&lanes](std::size_t a, std::size_t b) {
                     if (lanes[a].settled != lanes[b].settled)
                       return !lanes[a].settled;  // live first
                     return naturalLess(lanes[a].session, lanes[b].session);
                   });
  return order;
}

/// Move the focus among the SIBLING lanes (the live walk — the ←/→
/// keys while a lane is focused).
///
/// The walk is over the LANES ONLY: the MAIN transcript is not a sibling.
/// The Down key opens the subagent picker; Enter focuses the chosen lane;
/// Esc (or Up) returns to the main. The movement WRAPS: the last lane's
/// next is the first lane and vice versa.
///
/// A zero `dir` is a NO-OP: `current` comes back unchanged, even when it
/// is -1 (the caller only passes +1/-1; the rule keeps the edge honest).
///
/// @param laneCount how many lanes the order holds (0 = no lanes).
/// @param current the focused lane's index in the order (-1 = none of them —
///        the main, or a lane that just vanished).
/// @param dir the direction (+1 = next, -1 = previous).
/// @return the new index in the order, or -1 when there are no lanes.
inline int siblingStep(int laneCount, int current, int dir) {
  if (laneCount <= 0) return -1;
  if (dir == 0) return current;  // a no-op, even with no current lane
  if (current < 0 || current >= laneCount)
    return dir > 0 ? 0 : laneCount - 1;  // enter from the near end
  return ((current + dir) % laneCount + laneCount) % laneCount;
}

}  // namespace nexus

#endif  // NEXUS_LANE_NAV_H

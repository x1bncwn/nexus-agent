#ifndef NEXUS_TUI_ROW_ANCHOR_H
#define NEXUS_TUI_ROW_ANCHOR_H

#include <vector>

namespace nexus {

/// ONE part's layout contribution — the row-top anchor's input.
///
/// The app reads these from the parts registry (the SAME registry the
/// window read and the mouse walk walk ✓ — one truth ✓).
struct RowSpan {
  int id = -1;           ///< the part's id (the row's identity)
  bool visible = false;  ///< the part contributes rows
  int height = 0;       ///< the part's layout contribution (in rows)
};

/// The geometry of a row-top anchor: where the target row sits and how
/// tall the content is.
struct RowAnchor {
  int rowTop = 0;     ///< the target row's FIRST content row
  int content = 0;    ///< the content height (the visible rows' sum)
  bool found = false;  ///< the target row was in the list
};

/// The row-top anchor for the row with `targetId`.
///
/// A row that GROWS must open FROM ITS TOP ✓ — the header stays visible
/// ✓ and the row stays clickable ✓ (the 2026-11-24 live proof: the tail
/// pin yanked the view to the new end and the toggled row's header
/// scrolled out of sight ✓).
///
/// THE RULE (the one the window read follows ✓): the rows are counted in
/// PAINT order ✓ and the HIDDEN parts contribute NOTHING ✓. Counting a
/// hidden part lands the anchor one row too far — the toggled header
/// then sits exactly one row ABOVE the viewport ✓ (the live proof's
/// failure ✓).
///
/// A HIDDEN target row still has a position ✓ (the rows above it ✓) —
/// it simply contributes no height ✓.
///
/// @param rows the parts in paint order (the app builds them from the
///        parts registry ✓).
/// @param targetId the target row's part id.
/// @return the anchor: `found` is false when the row is not in the list.
inline RowAnchor anchorFor(const std::vector<RowSpan>& rows, int targetId) {
  RowAnchor a;
  bool before = true;  // the rows above the target ✓
  for (const auto& r : rows) {
    const int h = r.visible && r.height > 0 ? r.height : 0;
    if (before && r.id == targetId) {
      a.found = true;
      before = false;
    } else if (before) {
      a.rowTop += h;  // the rows above the target ✓
    }
    a.content += h;
  }
  return a;
}

}  // namespace nexus

#endif  // NEXUS_TUI_ROW_ANCHOR_H

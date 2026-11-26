#ifndef NEXUS_TUI_VIEWPORT_GEOMETRY_H
#define NEXUS_TUI_VIEWPORT_GEOMETRY_H

#include <optional>

namespace nexus {

/// The transcript's pin target: the content's last row sits ONE row above
/// the viewport's last line (the permanent blank under the content — it
/// never presses against the input row); 0 when everything fits.
///
/// The `+1` is the operator's 2026-10-18 ruling (the legacy `+2` read as
/// too much padding under the reply).
///
/// This is the SINGLE target every scroll path agrees on: the pin, the
/// clamp, the drag and the wheel. Two formulas disagreeing by a row made
/// the viewport bounce (the offset toggled by ±1 every frame).
inline int tailOffsetFor(int contentHeight, int viewportHeight) {
  if (viewportHeight <= 0 || contentHeight <= viewportHeight) return 0;
  return contentHeight - viewportHeight + 1;
}

/// Clamp a scroll offset into the legal range `[0, tailOffsetFor(...)]`.
///
/// The clamp uses the PIN target (not `contentHeight - viewportHeight`):
/// a user who scrolls to the bottom must land exactly where the pin
/// would put them — one row apart is a visible snap.
inline int clampOffset(int offset, int contentHeight, int viewportHeight) {
  const int maxOffset = tailOffsetFor(contentHeight, viewportHeight);
  if (offset < 0) return 0;
  if (offset > maxOffset) return maxOffset;
  return offset;
}

/// The wheel's new offset: three rows per notch (the library's step),
/// clamped to the legal range.
///
/// `wheelDelta` is negative for a wheel-up (scroll toward the top) and
/// positive for a wheel-down. The result is computed from the ACTIVE
/// view's own offset, so the wheel moves the focused lane — not the
/// hidden main's offset.
inline int wheelOffset(int offset, int wheelDelta, int contentHeight,
                       int viewportHeight) {
  const int step = wheelDelta < 0 ? -3 : 3;
  return clampOffset(offset + step, contentHeight, viewportHeight);
}

/// Does a mouse RELEASE re-arm the tail-follow?
///
/// The explicit bottom gesture is a DRAG that ended at the bottom — the
/// one drag-side path allowed to re-arm the follow (it clears the sticky
/// hold). A plain CLICK (a press + a release with no movement) is NOT
/// that gesture.
///
/// WHY (the 2026-11-24 live proof): a click that expands a parked
/// reasoning block anchors the viewport on that block's TOP — the offset
/// moves UP — and the layout has not run since the expansion, so the tail
/// the release compares against is the PRE-expansion one (often 0). The
/// click's release therefore read as "at the bottom", the follow was
/// re-armed, and the pin yanked the view to the new end: the toggled
/// block's header scrolled out of sight and the block could not be
/// collapsed again.
///
/// @param dragMoved did the press->release gesture actually move (a drag)?
/// @param offset the active view's offset at the release.
/// @param tailTarget the pin target the view is compared against.
/// @return true when the release is the explicit bottom gesture.
inline bool releaseRearmsFollow(bool dragMoved, int offset, int tailTarget) {
  if (!dragMoved) return false;
  return offset >= tailTarget - 1;
}

/// The position-based re-derivation of the tail-follow: is the view at
/// the tail?
///
/// @param manualHold the sticky hold is set (the operator is looking
///        somewhere else — a deliberate scroll or a deliberate anchor)?
/// @param offset the active view's offset.
/// @param tailTarget the pin target the view is compared against.
/// @return `std::nullopt` when the hold is set — **NO DECISION** (the
///         follow keeps its value; the hold is the operator's explicit
///         "I am looking elsewhere"); otherwise whether the view sits at
///         the tail.
///
/// WHY THE HOLD IS A VETO (the 2026-11-25 live proof): the
/// re-derivation runs in the LIVE-PAINT path — between a click and the
/// next layout the content height (and with it the tail) is STALE. A
/// stale tail reads "at the bottom" → the follow comes back → the pin
/// yanks the view to the new end — and the row the operator just expanded
/// is yanked out of sight. The deliberate anchor's sticky hold makes the
/// re-derivation make NO decision; the hold is cleared only by the
/// explicit gestures (the drag-release re-arm, the submit, the turn
/// start).
inline std::optional<bool> deriveFollow(bool manualHold, int offset,
                                        int tailTarget) {
  if (manualHold) return std::nullopt;
  return offset >= tailTarget - 1;
}

}  // namespace nexus

#endif  // NEXUS_TUI_VIEWPORT_GEOMETRY_H

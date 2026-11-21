#ifndef NEXUS_TUI_VIEWPORT_GEOMETRY_H
#define NEXUS_TUI_VIEWPORT_GEOMETRY_H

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

}  // namespace nexus

#endif  // NEXUS_TUI_VIEWPORT_GEOMETRY_H

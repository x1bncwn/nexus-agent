#ifndef NEXUS_TUI_STATUS_FIT_H
#define NEXUS_TUI_STATUS_FIT_H

// Status-bar width fitting: the pure decision layer, extracted from the
// render-time hook in src/main.cpp so it is unit-testable.
//
// Contract: the bar teaches ONE binding ("ctrl+p commands") and the model
// title is the ONLY shrinkable section. The fit therefore truncates the
// TITLE before it degrades the hint, and it recomputes from scratch every
// frame (a degrade-only ladder left the hint chopped forever, even once
// the title had shrunk enough to fit it again).
//
// Widths are display cells (not bytes, not codepoints).

namespace nexus {
namespace tui {

/// The bar's ONE key hint — the full form.
///
/// The LEADING space keeps the text off the "│" separator; exactly ONE
/// TRAILING space keeps the binding one cell off the bar's right edge
/// (the operator's 2026-12-02 ruling: both hint forms share the same
/// right inset).
inline const char* statusHintFull() { return " ctrl+p commands "; }

/// The bar's ONE key hint — the compact form (the narrow-bar ladder),
/// with the same one-cell right inset as the full form.
inline const char* statusHintCompact() { return " ctrl+p "; }

/// The hint ladder: the full binding, the bindings-only form, then none.
struct StatusFit {
  int hintWidth = 0;    // the chosen hint's display width (0 = no hint)
  int titleAllow = 0;   // the cells the title may occupy (0 = no title)
  int navWidth = 0;     // the nav segment's display width after fitting
  bool hintDegraded = false;  // true when the full hint did not fit
};

/// Fit the bar's right-pinned segments against the available width.
///
/// Priority (highest first):
///   1. the context gauge — never sacrificed;
///   2. the FULL hint ("ctrl+p commands") — the bar teaches one binding and
///      chopping it was the 2026-10-30 regression;
///   3. the nav marker (the focused lane);
///   4. the model title — the only truncatable section.
///
///   totalWidth       — the bar's realized display width
///   fixedWidth       — the sections that never shrink (the static left
///                      section + the context gauge)
///   navWidth         — the nav segment's current width
///   titleWidth       — the full title's width
///   fullHintWidth    — the full hint's width
///   compactHintWidth — the bindings-only hint's width
///   sepTotal         — the separators' total width
///   titleMin         — the narrowest title worth rendering
inline StatusFit fitStatusBar(int totalWidth,
                               int fixedWidth,
                               int navWidth,
                               int titleWidth,
                               int fullHintWidth,
                               int compactHintWidth,
                               int sepTotal,
                               int titleMin = 6) {
  StatusFit out;
  const int free = totalWidth - (sepTotal + fixedWidth);  // title + hint + nav
  const int avail = free - navWidth;                       // with the nav whole
  // The hint (full form first) is reserved before the title truncates.
  if (avail - fullHintWidth >= titleMin) {
    out.hintWidth = fullHintWidth;
  } else if (avail - compactHintWidth >= titleMin) {
    out.hintWidth = compactHintWidth;
  } else {
    out.hintWidth = 0;
  }
  int titleAllow = avail - out.hintWidth;
  if (titleAllow < titleMin) {
    // Not enough room: the nav marker yields (it is right-pinned, but the
    // hint and the title come first). Give the title its minimum, keeping
    // the best hint form that still fits.
    const int hintBest = (free - titleMin - fullHintWidth >= 0)
                             ? fullHintWidth
                             : ((free - titleMin - compactHintWidth >= 0)
                                    ? compactHintWidth
                                    : 0);
    out.hintWidth = hintBest;
    out.navWidth = free - titleMin - hintBest;
    if (out.navWidth < 0) out.navWidth = 0;
    if (out.navWidth > navWidth) out.navWidth = navWidth;
    titleAllow = free - out.navWidth - out.hintWidth;
  } else {
    out.navWidth = navWidth;
  }
  if (titleAllow < 0) titleAllow = 0;
  if (titleAllow > titleWidth) titleAllow = titleWidth;
  out.titleAllow = titleAllow;
  out.hintDegraded = (out.hintWidth != fullHintWidth);
  return out;
}

}  // namespace tui
}  // namespace nexus

#endif  // NEXUS_TUI_STATUS_FIT_H

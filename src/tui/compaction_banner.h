#ifndef NEXUS_TUI_COMPACTION_BANNER_H
#define NEXUS_TUI_COMPACTION_BANNER_H

// The compaction banner (opencode parity — the 2026-12-13 live audit).
//
// opencode's TUI renders a compaction as a hairline rule on each side of
// the label "Compaction · 183.3K in · 3.2K out" (the label + the
// compaction request's own usage), the whole row FAINT, and the summary
// itself as COLORED MARKDOWN below it
// (`packages/tui/src/routes/session/index.tsx` → `CompactionMessage`).
//
// The operator's pasted reference:
//   ─────────────────── Compaction · 183.3K in · 3.2K out ───────────────────
//
// The builders here are PURE (no terminal, no widget) so they can be
// pinned offline — `tests/test_compaction_banner.cpp`.
#include <cstdio>
#include <string>

#include <nexus_tui.hpp>

namespace nexus {

using nexustui::Color;
using nexustui::StyledText;

/// The hairline rule glyph (U+2500 BOX DRAWINGS LIGHT HORIZONTAL).
///
/// THE WIDTH: nexustui counts U+2500 as ONE cell (its wide list covers
/// CJK + emoji, never Box Drawing ✓), and the vendored narrow patch
/// covers Misc-Symbols/Dingbats (the phone-terminal's 1-cell fonts ✓).
/// So the rule's cell count equals its glyph count here — the same
/// arithmetic the grid uses when it paints the row ✓.
inline constexpr const char* kCompactionRule = "\u2500";

/// opencode's `Locale.number` shape: "183.3K", "3.2K", "999", "1.0M".
///
/// THE BOUNDARY: opencode switches to "M" at 999950 (999950/1000 would
/// round to "1000.0K" ✓ — the same guard, the same reason).
///
/// The decimal separator: `snprintf` follows the C locale's LC_NUMERIC;
/// the app never calls `setlocale`, so the C locale (".") is in force ✓.
inline std::string formatTokenCount(long long tokens) {
  if (tokens < 0) tokens = 0;
  char buf[64];
  if (tokens >= 999950) {
    std::snprintf(buf, sizeof(buf), "%.1fM",
                  static_cast<double>(tokens) / 1000000.0);
    return std::string(buf);
  }
  if (tokens >= 1000) {
    std::snprintf(buf, sizeof(buf), "%.1fK",
                  static_cast<double>(tokens) / 1000.0);
    return std::string(buf);
  }
  return std::to_string(tokens);
}

/// Repeat a UTF-8 glyph `n` times (a byte-wise repeat would cut the
/// multi-byte rule in half ✓).
inline std::string repeatGlyph(const char* glyph, int n) {
  std::string out;
  if (n <= 0 || !glyph) return out;
  const std::string unit(glyph);
  out.reserve(unit.size() * static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) out += unit;
  return out;
}

/// The banner's three pieces (the row's children).
///
/// WHY THREE PIECES AND NOT ONE STRING (the 2026-12-13 live capture): the
/// vendored `Paragraph`'s wrap counts BYTES, not cells
/// (`nexus_tui.hpp` → `Paragraph::wrap_text_static` uses `w.length()`) —
/// so the rule's 3-byte "─" counts as 3 cells and a banner built as one
/// string WRAPS onto three rows (the live capture: the rule, the label,
/// the rule — three rows ✓). The `Label` children render cell-accurately
/// (`prepare_text_for_render` + `visual_to_char_pos` ✓) and never wrap ✓.
struct CompactionBannerParts {
  /// The left rule's text (the "─" glyphs) ✓.
  std::string leftRule;
  /// The label's text (" Compaction · 183.3K in · 3.2K out ") ✓.
  std::string label;
  /// The right rule's text ✓.
  std::string rightRule;
  /// The pieces' CELL widths (the Labels' fixed_widths ✓).
  int leftCells = 0;
  int labelCells = 0;
  int rightCells = 0;
  /// The row's total width in cells ✓.
  int totalCells() const { return leftCells + labelCells + rightCells; }
};

/// The banner's pieces: the rule, the centered label, the rule.
///
/// `width` is the row's cell budget (the transcript's realized width ✓).
/// The label is centered: the leftover cells split evenly, the odd cell
/// going to the RIGHT rule (the label then sits half a cell left of the
/// center — opencode's own box splits the slack the same way ✓).
///
/// A row too narrow for the full label falls back to the bare
/// "Compaction" label (the usage suffix is dropped rather than wrapped
/// onto a second line ✓ — a banner that wraps is not a banner).
inline CompactionBannerParts buildCompactionBannerParts(long long inTokens,
                                                         long long outTokens,
                                                         int width) {
  CompactionBannerParts parts;
  std::string label = " Compaction ";
  if (inTokens > 0 || outTokens > 0) {
    const std::string usage = "\u00b7 " + formatTokenCount(inTokens) +
                              " in \u00b7 " + formatTokenCount(outTokens) +
                              " out";
    const std::string full = " Compaction " + usage + " ";
    if (width <= 0 ||
        nexustui::TextHelper::utf8_display_width(full) <= width) {
      label = full;
    }
  }
  parts.label = label;
  parts.labelCells = nexustui::TextHelper::utf8_display_width(label);
  int ruleCells = width - parts.labelCells;
  if (ruleCells < 0) ruleCells = 0;
  const int left = ruleCells / 2;
  const int right = ruleCells - left;
  parts.leftRule = repeatGlyph(kCompactionRule, left);
  parts.rightRule = repeatGlyph(kCompactionRule, right);
  parts.leftCells = left;
  parts.rightCells = right;
  return parts;
}

/// The banner as ONE styled string (the plain-text shape — the test's
/// seam ✓).
///
/// DO NOT hand this to a `Paragraph` (the wrap counts bytes ✓ — see
/// `CompactionBannerParts` ✓); the UI paints the three pieces as Labels ✓.
inline StyledText buildCompactionBanner(long long inTokens,
                                        long long outTokens, int width,
                                        const Color& ruleColor,
                                        const Color& labelColor) {
  const CompactionBannerParts parts =
      buildCompactionBannerParts(inTokens, outTokens, width);
  StyledText st;
  st.colored(parts.leftRule, ruleColor);
  st.colored(parts.label, labelColor);
  st.colored(parts.rightRule, ruleColor);
  return st;
}

}  // namespace nexus

#endif  // NEXUS_TUI_COMPACTION_BANNER_H

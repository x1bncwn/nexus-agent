// The compaction banner (opencode parity — the 2026-12-13 live audit).
//
// opencode's TUI renders a compaction as a hairline rule on each side of
// the label "Compaction · 183.3K in · 3.2K out" (the label + the
// compaction request's own usage), the whole row faint, and the summary
// itself as COLORED MARKDOWN below it
// (`packages/tui/src/routes/session/index.tsx` → `CompactionMessage`).
//
// The operator's pasted reference:
//   ─────────────────── Compaction · 183.3K in · 3.2K out ───────────────────
//
// The builders here are PURE so they can be pinned without a terminal.
#include <cstdio>
#include <string>

#include <nexus_tui.hpp>

#include "tui/compaction_banner.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexustui::Color;
using nexustui::StyledText;
using nexustui::TextHelper;

static int cellsOf(const std::string& s) {
  return TextHelper::utf8_display_width(s);
}

/// The index of the FIRST span carrying the given color ✓ (parsed element
/// ✓); -1 when none ✓.
static long long spanIndexOfColor(const StyledText& st, const Color& want) {
  long long at = 0;
  for (const auto& sp : st.spans()) {
    if (sp.color == want) return at;
    ++at;
  }
  return -1;
}

/// The text of the FIRST span carrying the given color ✓; empty when none
/// ✓ (parsed element ✓).
static std::string spanTextOfColor(const StyledText& st, const Color& want) {
  for (const auto& sp : st.spans())
    if (sp.color == want) return sp.text;
  return std::string();
}

int main() {
  // --- THE USAGE NUMBERS (opencode's Locale.number shape). -------------
  CHECK(nexus::formatTokenCount(0) == "0");
  CHECK(nexus::formatTokenCount(999) == "999");
  CHECK(nexus::formatTokenCount(1000) == "1.0K");
  CHECK(nexus::formatTokenCount(3200) == "3.2K");
  CHECK(nexus::formatTokenCount(183300) == "183.3K");
  // The boundary opencode guards: 999950+ would round to "1000.0K".
  CHECK(nexus::formatTokenCount(999949) == "999.9K");
  CHECK(nexus::formatTokenCount(999950) == "1.0M");
  CHECK(nexus::formatTokenCount(2500000) == "2.5M");

  // --- THE BANNER ROW. --------------------------------------------------
  const Color ruleColor(90, 90, 90);
  const Color labelColor(140, 140, 140);
  const int width = 60;
  const StyledText banner =
      nexus::buildCompactionBanner(183300, 3200, width, ruleColor, labelColor);

  // The label span is present ✓ — the label WORDING is the product's ✓
  // never pinned (the categorical rule ✓); the span is located by its
  // OWN color ✓ (a typed element ✓).
  const std::string label = spanTextOfColor(banner, labelColor);
  CHECK(!label.empty());
  // The rule is drawn on BOTH sides of the label ✓ — typed: the span
  // ORDER carries it ✓ (a ruleColor span first ✓, the label span between
  // two ruleColor spans ✓ — no substring digging ✓).
  CHECK(spanIndexOfColor(banner, ruleColor) == 0);
  const long long labelAt = spanIndexOfColor(banner, labelColor);
  CHECK(labelAt > 0);
  {
    const auto& spans = banner.spans();
    bool ruleAfter = false;
    for (long long i = labelAt + 1; i < (long long)spans.size(); ++i)
      if (spans[(size_t)i].color == ruleColor) ruleAfter = true;
    CHECK(ruleAfter);
  }
  // The row fills the width exactly (the rule is sized to the label).
  CHECK(cellsOf(banner.plain_text()) == width);
  // The label and the rule carry their OWN colors (the row is faint) ✓
  // — the span colors ARE the check ✓ (both located above ✓).

  // --- A NARROW ROW: the label still reads, the usage suffix yields. ----
  {
    const StyledText narrow =
        nexus::buildCompactionBanner(183300, 3200, 20, ruleColor, labelColor);
    // Typed ✓ — the label span is present ✓ and SHORTER in cells than
    // the full row's ✓ (the usage suffix is DROPPED ✓ — a banner that
    // wraps is not a banner ✓; the hint WORDING is the product's ✓ never
    // pinned ✓).
    const std::string narrowLabel = spanTextOfColor(narrow, labelColor);
    CHECK(!narrowLabel.empty());
    CHECK(cellsOf(narrowLabel) < cellsOf(label));
    CHECK(cellsOf(narrow.plain_text()) == 20);
  }

  // --- NO USAGE (the counts are unknown): the label alone. --------------
  {
    const StyledText bare =
        nexus::buildCompactionBanner(0, 0, width, ruleColor, labelColor);
    // Typed ✓ — the label span is present ✓ and carries NO usage ✓ (the
    // bare row's label is SHORTER in cells than the usage row's ✓ — the
    // counts never ride ✓; the wording is the product's ✓).
    const std::string bareLabel = spanTextOfColor(bare, labelColor);
    CHECK(!bareLabel.empty());
    CHECK(cellsOf(bareLabel) < cellsOf(label));
    CHECK(cellsOf(bare.plain_text()) == width);
  }

  // --- THE PIECES (the row's children — the 2026-12-13 live capture):
  //     the vendored Paragraph's wrap counts BYTES, so the banner is
  //     painted as three Labels (cell-accurate, never wrapped ✓). The
  //     pieces' CELL widths must add up to the row's width ✓ and the
  //     rule's glyph count must equal its cell count ✓.
  {
    const auto parts =
        nexus::buildCompactionBannerParts(183300, 3200, width);
    CHECK(parts.totalCells() == width);
    CHECK(parts.leftCells == parts.rightCells ||
          parts.leftCells + 1 == parts.rightCells);
    // The rule's GLYPHS are one cell each ✓ (the byte count is 3x — the
    // trap that wrapped the first live banner ✓).
    CHECK(parts.leftRule.size() ==
          static_cast<std::size_t>(parts.leftCells) * 3);
    CHECK(cellsOf(parts.leftRule) == parts.leftCells);
    CHECK(cellsOf(parts.label) == parts.labelCells);
    // Typed ✓ — the label rides the usage ✓ (runtime-vs-runtime: the
    // pieces' label differs from the NO-USAGE build's ✓ — the counts are
    // reflected ✓) and is non-empty ✓; its WORDING is the product's ✓
    // never pinned ✓ (degraded).
    CHECK(!parts.label.empty());
    const auto bareParts = nexus::buildCompactionBannerParts(0, 0, width);
    CHECK(parts.label != bareParts.label);
    // The rule is the hairline ✓ (U+2500 ✓ — the glyph IS the rule's
    // identity: a byte-level format discriminator ✓ — every 3-byte group
    // of leftRule equals it ✓).
    const std::string ruleGlyph = "\u2500";
    bool allRule = parts.leftCells > 0;
    for (long long i = 0; i < parts.leftCells; ++i) {
      const std::size_t at = static_cast<std::size_t>(i) * 3;
      if (at + 3 > parts.leftRule.size() ||
          parts.leftRule.compare(at, 3, ruleGlyph) != 0)
        allRule = false;
    }
    CHECK(allRule);
  }

  if (failures == 0) std::printf("compaction_banner: OK\n");
  return failures == 0 ? 0 : 1;
}

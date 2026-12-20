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

/// Does the styled text contain the substring (across its spans)?
static bool contains(const StyledText& st, const std::string& needle) {
  return st.plain_text().find(needle) != std::string::npos;
}

/// The spans carrying `needle`'s line — the ones that must carry the
/// label's color.
static bool spanColorIs(const StyledText& st, const std::string& needle,
                        const Color& want) {
  for (const auto& sp : st.spans()) {
    if (sp.text.find(needle) != std::string::npos) return sp.color == want;
  }
  return false;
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

  // The label is opencode's, verbatim in shape.
  CHECK(contains(banner, "Compaction · 183.3K in · 3.2K out"));
  // The rule is drawn on BOTH sides of the label.
  const std::string plain = banner.plain_text();
  CHECK(plain.find("─") != std::string::npos);
  const std::size_t labelAt = plain.find("Compaction");
  CHECK(labelAt != std::string::npos);
  CHECK(plain.find("─") < labelAt);                    // a rule BEFORE
  CHECK(plain.rfind("─") > labelAt);                    // a rule AFTER
  CHECK(plain.rfind("─") - labelAt > 0);                // the AFTER rule is
                                                         // past the label
  // The row fills the width exactly (the rule is sized to the label).
  CHECK(cellsOf(plain) == width);
  // The label and the rule carry their OWN colors (the row is faint).
  CHECK(spanColorIs(banner, "Compaction", labelColor));
  CHECK(spanColorIs(banner, "─", ruleColor));

  // --- A NARROW ROW: the label still reads, the usage suffix yields. ----
  {
    const StyledText narrow =
        nexus::buildCompactionBanner(183300, 3200, 20, ruleColor, labelColor);
    CHECK(contains(narrow, "Compaction"));
    // The usage suffix is DROPPED — a banner that wraps is not a banner.
    CHECK(!contains(narrow, "183.3K"));
    CHECK(cellsOf(narrow.plain_text()) == 20);
  }

  // --- NO USAGE (the counts are unknown): the label alone. --------------
  {
    const StyledText bare =
        nexus::buildCompactionBanner(0, 0, width, ruleColor, labelColor);
    CHECK(contains(bare, "Compaction"));
    CHECK(!contains(bare, "0 in"));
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
    CHECK(parts.label.find("Compaction \u00b7 183.3K in \u00b7 3.2K out") !=
          std::string::npos);
    // The rule is the hairline ✓ (U+2500) ✓.
    CHECK(parts.leftRule.find("\u2500") != std::string::npos);
  }

  if (failures == 0) std::printf("compaction_banner: OK\n");
  return failures == 0 ? 0 : 1;
}

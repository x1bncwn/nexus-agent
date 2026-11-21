// ContextGauge: the status bar's context-gauge text + percentage.
//
// The gauge is the FOCUSED VIEW's occupancy: the main's own numbers, or
// the focused child lane's (the per-child usage channel). The formatting
// moved here UNCHANGED so it can be pinned without a terminal.
//
// The strings are byte-exact with the status bar's painted section — the
// LEADING space is part of it (the gauge sits one cell off its separator),
// and the TRAILING space is GONE (the operator's 2026-11-21 ruling: the
// gauge sits as far right as it can go, flush against its separator).
#include <cstdio>

#include "tui/context_gauge.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::formatContextGauge;

int main() {
  // --- the compact form ---------------------------------------------------
  {
    auto g = formatContextGauge(44500, 1000000);
    CHECK(g.text == " 44.5K/1M 4%");
    CHECK(g.percent == 4);
  }
  // --- 1.5M and the "no trailing .0" rule --------------------------------
  {
    CHECK(formatContextGauge(1500000, 4000000).text == " 1.5M/4M 37%");
    CHECK(formatContextGauge(1000, 2000).text == " 1K/2K 50%");
  }
  // --- the unresolved window: "?" instead of a fake % ---------------------
  {
    auto g = formatContextGauge(44500, 0);
    CHECK(g.text == " 44.5K/?");
    CHECK(g.percent == 0);
  }
  // --- the percent clamps at 99 (never 100) ------------------------------
  {
    auto g = formatContextGauge(1000000, 1000000);
    CHECK(g.percent == 99);
    CHECK(g.text == " 1M/1M 99%");
  }
  // --- under 1000 tokens: the plain number --------------------------------
  {
    CHECK(formatContextGauge(999, 1000000).text == " 999/1M 0%");
  }
  // --- a lane with no usage yet: the empty gauge -------------------------
  {
    auto g = formatContextGauge(0, 0);
    CHECK(g.text == " 0/?");
    CHECK(g.percent == 0);
  }

  // --- THE FOCUSED VIEW'S SELECTION (the 2026-11-20 lane view) -----------
  // The live proof caught the bug this pins: a focused lane showed the
  // PARENT's occupancy on the status bar (the gauge was repainted only
  // by unrelated events). The rule: a focused lane shows ITS OWN
  // numbers, the parent's otherwise — NEVER the parent's while a lane is
  // focused.
  {
    nexus::GaugeNumbers parent{16900, 128000};
    nexus::GaugeNumbers lane{45000, 128000};
    // The main focused -> the parent's numbers.
    auto g = nexus::formatFocusedGauge(false, parent, lane);
    CHECK(g.text == " 16.9K/128K 13%");
    CHECK(g.percent == 13);
    // A lane focused -> the LANE's numbers (the child's 45K, not the
    // parent's 16.9K).
    g = nexus::formatFocusedGauge(true, parent, lane);
    CHECK(g.text == " 45K/128K 35%");
    CHECK(g.percent == 35);
    // A focused lane with NO usage yet -> honest "0/?" (never the
    // parent's occupancy).
    g = nexus::formatFocusedGauge(true, parent, nexus::GaugeNumbers{});
    CHECK(g.text == " 0/?");
    CHECK(g.percent == 0);
  }

  if (failures) std::printf("child_usage: %d failure(s)\n", failures);
  else std::printf("child_usage: OK\n");
  return failures ? 1 : 0;
}

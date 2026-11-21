// ContextGauge: the status bar's context-gauge text + percentage.
//
// The gauge is the FOCUSED VIEW's occupancy: the main's own numbers, or
// the focused child lane's (the per-child usage channel). The formatting
// moved here UNCHANGED so it can be pinned without a terminal.
//
// The strings are byte-exact with the status bar's historical output — the
// leading/trailing spaces are part of the painted section.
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
    CHECK(g.text == " 44.5K/1M 4% ");
    CHECK(g.percent == 4);
  }
  // --- 1.5M and the "no trailing .0" rule --------------------------------
  {
    CHECK(formatContextGauge(1500000, 4000000).text == " 1.5M/4M 37% ");
    CHECK(formatContextGauge(1000, 2000).text == " 1K/2K 50% ");
  }
  // --- the unresolved window: "?" instead of a fake % ---------------------
  {
    auto g = formatContextGauge(44500, 0);
    CHECK(g.text == " 44.5K/? ");
    CHECK(g.percent == 0);
  }
  // --- the percent clamps at 99 (never 100) ------------------------------
  {
    auto g = formatContextGauge(1000000, 1000000);
    CHECK(g.percent == 99);
    CHECK(g.text == " 1M/1M 99% ");
  }
  // --- under 1000 tokens: the plain number --------------------------------
  {
    CHECK(formatContextGauge(999, 1000000).text == " 999/1M 0% ");
  }
  // --- a lane with no usage yet: the empty gauge -------------------------
  {
    auto g = formatContextGauge(0, 0);
    CHECK(g.text == " 0/? ");
    CHECK(g.percent == 0);
  }

  if (failures) std::printf("child_usage: %d failure(s)\n", failures);
  else std::printf("child_usage: OK\n");
  return failures ? 1 : 0;
}

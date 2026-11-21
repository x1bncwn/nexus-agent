// Status-bar width fitting: the pure decision layer (src/tui/status_fit.h).
// No TUI, no terminal — widths are display cells.

#include <cstdio>
#include <string>

#include "tui/status_fit.h"

static int g_failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      ++g_failures;                                                        \
    }                                                                      \
  } while (0)

// The operator's 72-column terminal: the static left section (3), the
// context gauge (17), five separators (15), the title (22 — "Minimax M3.1
// Flash · max"), the hint (16 — " ctrl+p commands") and the filler.
//
// The hint carries NO trailing pad (the operator's 2026-11-21 ruling: the
// binding sits as far right as it can go, flush against the bar's edge).
static constexpr int kWidth = 71;
static constexpr int kFixed = 3 + 17;   // static section + gauge
static constexpr int kSep = 15;         // 5 gaps x " │ "
static constexpr int kTitle = 22;
static constexpr int kHintFull = 16;
static constexpr int kHintCompact = 7;

// THE HINT'S TEXT (the operator's 2026-11-21 ruling): the trailing space
// is GONE — the binding sits flush against the bar's right edge, as far
// right as it can be without being obstructed. The leading space keeps it
// off the "│" separator.
static void test_the_hint_has_no_trailing_space() {
  const std::string full = nexus::tui::statusHintFull();
  const std::string compact = nexus::tui::statusHintCompact();
  CHECK(!full.empty());
  CHECK(!compact.empty());
  CHECK(full.back() != ' ');
  CHECK(compact.back() != ' ');
  CHECK(full == " ctrl+p commands");
  CHECK(compact == " ctrl+p");
  CHECK((int)full.size() == kHintFull);
  CHECK((int)compact.size() == kHintCompact);
}

// The regression (2026-10-30): the hint was chopped to "ctrl+p" even though
// the title could lose a single cell and keep "ctrl+p commands" whole.
static void test_hint_survives_when_the_title_can_yield_one_cell() {
  // avail = 72 - (15 + 20) = 37; the full hint (16) + the title (22) = 38,
  // one cell over -> the title truncates, the hint stays whole.
  const auto fit = nexus::tui::fitStatusBar(72, kFixed, 0, kTitle,
                                             kHintFull, kHintCompact, kSep);
  CHECK(fit.hintWidth == kHintFull);
  CHECK(!fit.hintDegraded);
  CHECK(fit.titleAllow == 21);  // one cell less than the full title
}

// A wide bar: everything fits, nothing is degraded or truncated.
static void test_wide_bar_keeps_everything() {
  const auto fit = nexus::tui::fitStatusBar(120, kFixed, 0, kTitle,
                                             kHintFull, kHintCompact, kSep);
  CHECK(fit.hintWidth == kHintFull);
  CHECK(fit.titleAllow == kTitle);
  CHECK(!fit.hintDegraded);
}

// A narrow bar: the title truncates first, the hint only degrades when the
// title is already at its minimum.
static void test_narrow_bar_degrades_the_hint_last() {
  // avail = 53 - 35 = 18; the full hint would leave the title 2 cells
  // (< 6), so the hint degrades to the bindings-only form.
  const auto fit = nexus::tui::fitStatusBar(53, kFixed, 0, kTitle,
                                             kHintFull, kHintCompact, kSep);
  CHECK(fit.hintDegraded);               // the full hint no longer fits
  CHECK(fit.hintWidth == kHintCompact);  // the bindings-only form
  CHECK(fit.titleAllow == 11);           // the title keeps the remainder
}

// A very narrow bar: no hint at all, the title keeps what is left.
static void test_very_narrow_bar_drops_the_hint() {
  const auto fit = nexus::tui::fitStatusBar(38, kFixed, 0, kTitle,
                                             kHintFull, kHintCompact, kSep);
  CHECK(fit.hintWidth == 0);
  CHECK(fit.hintDegraded);
  CHECK(fit.titleAllow == 3);  // 38 - 35 = 3 cells for the title
}

// The nav marker (the focused lane) yields BEFORE the hint degrades: the
// bar's one binding outranks the transient lane marker.
static void test_nav_yields_before_the_hint_degrades() {
  const int nav = 28;  // " · viewing bg lane — Esc to return "
  const auto fit = nexus::tui::fitStatusBar(60, kFixed, nav, kTitle,
                                             kHintFull, kHintCompact, kSep);
  CHECK(fit.navWidth < nav);          // the nav gave space
  CHECK(fit.hintWidth == kHintFull);   // the hint stayed whole
  CHECK(fit.titleAllow == 6);          // the title kept its minimum
}

// The fit is deterministic: the same widths always yield the same answer
// (the old ladder measured the PREVIOUS frame's truncated title, so the
// degradation was sticky and the hint never came back).
static void test_fit_is_stable_across_repeated_calls() {
  const auto a = nexus::tui::fitStatusBar(kWidth, kFixed, 0, kTitle,
                                           kHintFull, kHintCompact, kSep);
  const auto b = nexus::tui::fitStatusBar(kWidth, kFixed, 0, kTitle,
                                           kHintFull, kHintCompact, kSep);
  CHECK(a.hintWidth == b.hintWidth);
  CHECK(a.titleAllow == b.titleAllow);
  CHECK(a.hintDegraded == b.hintDegraded);
}

int main() {
  test_the_hint_has_no_trailing_space();
  test_hint_survives_when_the_title_can_yield_one_cell();
  test_wide_bar_keeps_everything();
  test_narrow_bar_degrades_the_hint_last();
  test_very_narrow_bar_drops_the_hint();
  test_nav_yields_before_the_hint_degrades();
  test_fit_is_stable_across_repeated_calls();

  if (g_failures == 0) {
    std::printf("ALL STATUS-FIT TESTS PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "%d status-fit test(s) FAILED\n", g_failures);
  return 1;
}

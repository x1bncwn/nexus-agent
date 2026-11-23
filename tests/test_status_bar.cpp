// StatusBar: the bar's BACKGROUND.
//
// The operator's 2026-11-22 ruling: the status bar paints on the
// TERMINAL's own background — no band. The widget had no way to ask for
// it (`bg_color.resolve(Theme::current().panel_bg)` resolved a default
// color to the panel's background, so a bar ALWAYS painted a band), so
// the fork grows the opt-in `transparent_background` flag.
//
// This suite pins BOTH sides of the contract:
//   1. the DEFAULT (upstream): the bar fills with the theme's panel_bg —
//      the opt-in flag does not change anyone else's rendering;
//   2. the TRANSPARENT bar: every cell carries the DEFAULT background
//      color (the renderer emits SGR 49 → the terminal's own background),
//      and the foreground is untouched.
#include <cstdio>

#include <nexus_tui.hpp>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using namespace nexustui;

/// Render the bar into a fresh 8x1 buffer at the origin.
static void renderBar(StatusBar& bar, Buffer& buf) {
  bar.x = 0;
  bar.y = 0;
  bar.width = 8;
  bar.height = 1;
  bar.render(buf);
}

int main() {
  // --- 1. The DEFAULT: the bar fills with the theme's panel_bg ---------
  {
    StatusBar bar;
    bar.add_section(StyledText("x"), 1);
    Buffer buf(8, 1);
    renderBar(bar, buf);
    CHECK(!buf.get(0, 0).bg_color.is_default);
    CHECK(buf.get(0, 0).bg_color == Theme::current().panel_bg);
  }

  // --- 2. THE TRANSPARENT BAR: the terminal's own background ------------
  {
    StatusBar bar;
    bar.transparent_background = true;
    bar.add_section(StyledText("x"), 1);
    Buffer buf(8, 1);
    renderBar(bar, buf);
    // EVERY cell — the fill covers the whole bar, not just the section.
    CHECK(buf.get(0, 0).bg_color.is_default);
    CHECK(buf.get(7, 0).bg_color.is_default);
    // The FOREGROUND is untouched (the themed foreground).
    CHECK(buf.get(0, 0).fg_color == Theme::current().foreground);
  }

  if (failures == 0) std::printf("status_bar: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

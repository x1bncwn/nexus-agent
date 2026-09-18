#ifndef NEXUS_TUI_THEME_H
#define NEXUS_TUI_THEME_H

// Theme registry: maps friendly names to nexustui Theme instances. One custom
// theme ("Nexus Elegant") sits alongside the nexustui built-ins so the look is
// data, not a hardcoded block in main.cpp. Add new custom themes here (or a
// separate src/tui/themes/*.h) and register them in themeNames()/themeFromName.

#include <nexus_tui.hpp>
#include <string>
#include <vector>

namespace nexus {

using namespace nexustui;

// "Nexus Elegant": one signature violet accent (#A78BFA) against a warm
// near-black surface hierarchy. Spend the boldness in ONE place — the agent
// label, the active prompt border, the busy spinner — and let everything
// else recede into quiet warm-gray chrome (the "single point of light"
// move claudex makes with its `claude` purple, chalked violet here so it's
// ours). Deeper-than-Base background keeps pastel Catppuccin from washing
// out; the accent now reads as high-chroma against #121117.
//
// Self-contained: sets all 24 Theme fields, so it does NOT depend on (or get
// contaminated by) whatever base theme was previously installed.
inline Theme NexusElegant() {
  Theme t;
  t.background   = Color(18, 17, 23);     // #121117 — deep near-black
  t.foreground   = Color(226, 224, 231);  // #E2E0E7 — body text
  t.panel_bg     = Color(27, 26, 33);     // #1B1A21 — warm surface lift
  t.panel_fg     = t.foreground;
  t.border       = Color(46, 45, 56);     // #2E2D38 — hairline frame
  t.border_focus = Color(167, 139, 250);  // #A78BFA — the violet accent
  t.input_bg     = Color(27, 26, 33);     // #1B1A21
  t.input_fg     = t.foreground;
  t.hover        = Color(42, 41, 54);     // #2A2936 — list/picker highlight
  t.selection    = Color(42, 41, 54);     // #2A2936
  t.primary      = Color(167, 139, 250);  // #A78BFA — you-label, live accent
  t.secondary    = Color(138, 135, 149);  // #8A8795 — tool/system dim text
  t.success      = Color(126, 230, 160);  // #7EE6A0 — agent label, done
  t.warning      = Color(245, 222, 163);  // #F5DEA3 — spinner-busy, [cmd]
  t.error        = Color(255, 123, 136);  // #FF7B88 — errors
  t.scrollbar_track = Color(18, 17, 23);  // #121117 — recede into bg
  t.scrollbar_thumb = Color(42, 41, 54);  // #2A2936 — recede (selection)
  t.input_placeholder = Color(91, 88, 102);  // #5B5866 — placeholder/gray
  t.table_header_bg        = t.border;
  t.table_header_fg        = t.foreground;
  t.table_header_bg_focus  = t.border_focus;
  t.table_header_fg_focus  = t.background;
  t.menubar_bg = Color(18, 17, 23);  // #121117
  t.menubar_fg = t.foreground;
  return t;
}

// "Claude": borderless, terminal-native — mirrors Claude Code's V2 dark UI,
// whose surface is *pure black* (clawd_background rgb(0,0,0)), body text is
// *pure white* (rgb(255,255,255)), and the accent is Claude's brand orange
// rgb(215,119,87). Flat surfaces, no hairline frames — the border chrome is
// removed structurally in main.cpp (Border widgets → Vertical), so border /
// border_focus are set to panel_bg to keep any residual line invisible. The
// "you" message grey band uses claudex's userMessageBackground rgb(55,55,55);
// there's no Theme field for it, so main.cpp bakes it directly onto the
// operator paragraph's bg_color.
inline Theme ClaudeDark() {
  Theme t;
  t.background   = Color(0, 0, 0);        // black — clawd_background
  t.foreground   = Color(255, 255, 255);  // white — claudex `text`
  t.panel_bg     = Color(24, 24, 24);     // near-black surface lift (panels)
  t.panel_fg     = t.foreground;
  t.border       = t.panel_bg;            // == panel_bg → invisible frame
  t.border_focus = t.panel_bg;            // no focused-outline (borderless)
  t.input_bg     = Color(24, 24, 24);     // prompt tint sits on black
  t.input_fg     = t.foreground;
  t.hover        = Color(44, 44, 44);     // messageActionsBackground-ish
  t.selection    = Color(38, 79, 120);    // selectionBg blue (VS Code dark)
  t.primary      = Color(215, 119, 87);   // Claude orange — the accent
  t.secondary    = Color(153, 153, 153);  // `inactive` grey
  t.success      = Color(78, 186, 101);   // claudex `success` green
  t.warning      = Color(255, 193, 7);    // claudex `warning` amber
  t.error        = Color(255, 107, 128);  // claudex `error` red
  t.scrollbar_track = Color(0, 0, 0);     // recede into black
  t.scrollbar_thumb = Color(44, 44, 44);  // hover grey
  t.input_placeholder = Color(153, 153, 153);  // `inactive` grey placeholder
  t.table_header_bg        = Color(24, 24, 24);
  t.table_header_fg        = t.foreground;
  t.table_header_bg_focus  = t.primary;
  t.table_header_fg_focus  = t.background;
  t.menubar_bg = Color(0, 0, 0);
  t.menubar_fg = t.foreground;
  return t;
}

// Ordered list of selectable theme names (index aligns with themeFromName's
// dispatch). Custom themes lead so the accent look is the default surface.
inline const std::vector<std::string>& themeNames() {
  static const std::vector<std::string> names = {
      "claude", "nexus-elegant", "dark", "light", "nord", "tokyonight",
      "solarized-light"};
  return names;
}

// Resolve a friendly name to a Theme. Unknown names fall back to Claude
// so a typo in config.json never leaves the app in an unset/blank palette.
inline Theme themeFromName(const std::string& name) {
  if (name == "nexus-elegant") return NexusElegant();
  if (name == "dark") return Theme::Dark();
  if (name == "light") return Theme::Light();
  if (name == "nord") return Theme::Nord();
  if (name == "tokyonight") return Theme::TokyoNight();
  if (name == "solarized-light") return Theme::SolarizedLight();
  return ClaudeDark();  // default + fallback
}

}  // namespace nexus

#endif  // NEXUS_TUI_THEME_H
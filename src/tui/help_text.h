#ifndef NEXUS_TUI_HELP_TEXT_H
#define NEXUS_TUI_HELP_TEXT_H

/**
 * @file help_text.h
 * @brief The Ctrl+P command palette's lines: the pure text, extracted so
 * the ADVERTISED bindings can be pinned (the 2026-11-21 finding: the help
 * still claimed "Up/Dn/PgUp/PgDn scroll" after the plain arrows moved to
 * the input line — the help LIES when the map changes).
 *
 * The keys line is the user-facing mirror of src/tui/lane_keys.h: the
 * plain ARROWS are the INPUT's (the caret), the ALT family owns the views.
 */

namespace nexus {
namespace tui {

/// The palette's command line (the slash commands).
inline const char* helpCommandsLine() {
  return "/init | /compact | /models | /model <name> | /session <name> "
         "| /sessions | /theme | /quit";
}

/// The palette's tool line (the tools the agent can call).
inline const char* helpToolsLine() {
  return "tools: shell read_file write_file edit_file glob grep "
         "web_search todo think remember ask_user";
}

/// The palette's KEY line: the bindings the app actually owns.
///
/// THE ALT FAMILY IS ADVERTISED (the operator's 2026-11-21 finding: the
/// Alt bindings were not advertised anywhere) and the PLAIN ARROWS are
/// NOT claimed as scroll keys — they are the input's (the caret). The
/// plain PgUp/PgDn/Home/End still scroll, so they stay.
///
/// EVERY Alt binding the app registers is named here (src/main.cpp):
/// Alt+Up/Down/PgUp/PgDn/Home/End scroll the focused view, Alt+Left/Right
/// walk the sibling lanes, and Alt+Right from the main opens the picker.
inline const char* helpKeysLine() {
  return "keys: PgUp/PgDn scroll · Home/End jump · Alt+↑/↓ scroll · "
         "Alt+PgUp/Alt+PgDn scroll · Alt+Home/Alt+End jump · "
         "Alt+←/→ lanes (from main: Alt+→ picker, Alt+← none) · "
         "plain ←/→ caret · Ctrl+T think · Enter send/queue · Ctrl+S steer · "
         "Esc/Ctrl+G interrupt · Ctrl+P commands";
}

}  // namespace tui
}  // namespace nexus

#endif  // NEXUS_TUI_HELP_TEXT_H

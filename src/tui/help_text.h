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
 * plain ARROWS are the SESSION keys (the history, the picker, the parent,
 * the siblings — opencode's ✓), the scroll family is opencode's
 * (PgUp/PgDn/Home/End + the ctrl+alt line/half-page/page keys ✓), and the
 * ALT ARROW FAMILY IS GONE ✓ (the 2026-11-22 ruling ✓).
 */

namespace nexus {
namespace tui {

/// The palette's command line (the slash commands).
inline const char* helpCommandsLine() {
  return "/init | /compact | /distill | /models | /model <name> | /session <name> "
         "| /sessions | /theme | /config | /quit";
}

/// The palette's tool line (the tools the agent can call).
inline const char* helpToolsLine() {
  return "tools: shell read_file write_file edit_file glob grep "
         "web_search todo think remember ask_user";
}

/// The palette's KEY line: the bindings the app actually owns.
///
/// THE MAP IS opencode's (the 2026-11-22 ruling ✓ — "WE SAID OPENCODE
/// KEYS NOT ALT+KEYS" ✓): the plain ARROWS are the session keys ✓ (the
/// prompt history in the main ✓ — the parent/picker/siblings in a lane
/// ✓), the scroll family is opencode's ✓ (the page/home/end keys ✓ plus
/// the ctrl+alt line/half-page/page keys ✓), and Ctrl+G is the FIRST
/// message ✓ (the interrupt is Esc alone ✓).
///
/// EVERY binding the app registers is named here (src/main.cpp): the
/// plain arrows, PgUp/PgDn/Home/End, the ctrl+alt family, alt+home,
/// ctrl+g, ctrl+t, enter, ctrl+s, esc and ctrl+p.
inline const char* helpKeysLine() {
  return "keys: ↑/↓ history (from a lane: ↑ parent, ↓ picker) · "
         "←/→ caret (from a lane: siblings) · PgUp/PgDn scroll · "
         "Home/End jump · Ctrl+G/Alt+Home first · Ctrl+Alt+G last · "
         "Ctrl+Alt+Y/E line · Ctrl+Alt+U/D half page · Ctrl+Alt+B/F page · "
         "Ctrl+T think · Enter send/queue · Ctrl+S steer · "
         "Esc parent/interrupt · Ctrl+P commands";
}

}  // namespace tui
}  // namespace nexus

#endif  // NEXUS_TUI_HELP_TEXT_H

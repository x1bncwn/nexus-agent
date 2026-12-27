// The Ctrl+P command palette's advertised text (src/tui/help_text.h).
//
// The 2026-11-21 finding: the help still claimed "Up/Dn/PgUp/PgDn scroll"
// after the plain arrows moved to the INPUT line (the lane view's ruling)
// — the help LIES when the key map changes. The pure text is pinned here
// so the advertisement cannot drift from src/tui/lane_keys.h again.
//
// THE OPERATOR'S RULE (2026-11-24): NO STRING MATCHING IN THE TESTS ✓
// — the assertions are EXACT GOLDEN EQUALITY ✓ (the whole line ✓ — not
// a prose substring ✓). A substring test would pass while the line
// LIES about a binding it no longer owns ✓ (the defect this suite
// exists to catch ✓).

#include <cstdio>
#include <string>

#include "tui/help_text.h"

static int g_failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      ++g_failures;                                                        \
    }                                                                      \
  } while (0)

// THE GOLDEN (the 2026-11-22 ruling: opencode's keys ✓ — the Alt arrow
// family is GONE ✓ — the plain arrows are the session keys ✓ — Ctrl+G is
// the first message ✓ and Esc alone interrupts ✓).
static const char* kGoldenKeys =
    "keys: ↑/↓ history (from a lane: ↑ parent, ↓ picker) · "
    "←/→ caret (from a lane: siblings) · PgUp/PgDn scroll · "
    "Home/End jump · Ctrl+G/Alt+Home first · Ctrl+Alt+G last · "
    "Ctrl+Alt+Y/E line · Ctrl+Alt+U/D half page · Ctrl+Alt+B/F page · "
    "Ctrl+T think · Enter send/queue · Ctrl+S steer · "
    "Esc parent/interrupt · Ctrl+P commands";

// The keys line IS the golden (the exact advertisement ✓).
static void test_the_keys_line_is_the_golden() {
  const std::string keys = nexus::tui::helpKeysLine();
  CHECK(keys == kGoldenKeys);
}

// The palette's other two lines (the commands + the tools) — the exact
// golden equality ✓ (no substring matching ✓).
static void test_the_palette_lists_the_commands_and_the_tools() {
  const std::string commands = nexus::tui::helpCommandsLine();
  const std::string tools = nexus::tui::helpToolsLine();
  CHECK(commands ==
        "/init | /compact | /distill | /models | /model <name> | /session <name> "
        "| /sessions | /theme | /config | /quit");
  CHECK(tools ==
        "tools: shell read_file write_file edit_file glob grep "
        "web_search todo think remember ask_user");
}

int main() {
  test_the_keys_line_is_the_golden();
  test_the_palette_lists_the_commands_and_the_tools();

  if (g_failures == 0) {
    std::printf("ALL HELP-TEXT TESTS PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "%d help-text test(s) FAILED\n", g_failures);
  return 1;
}

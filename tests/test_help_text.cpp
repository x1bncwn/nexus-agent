// The Ctrl+P command palette's advertised text (src/tui/help_text.h).
//
// The 2026-11-21 finding: the help still claimed "Up/Dn/PgUp/PgDn scroll"
// after the plain arrows moved to the INPUT line (the lane view's ruling)
// — the help LIES when the key map changes. The pure text is pinned here
// so the advertisement cannot drift from src/tui/lane_keys.h again.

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

// The keys line must ADVERTISE the Alt family (the lanes' owner) — the
// operator's finding: "the Alt bindings are not advertised anywhere".
static void test_the_keys_line_advertises_the_alt_family() {
  const std::string keys = nexus::tui::helpKeysLine();
  CHECK(keys.find("Alt+") != std::string::npos);
  CHECK(keys.find("\xE2\x86\x91/\xE2\x86\x93") != std::string::npos);  // Up/Down
  CHECK(keys.find("Alt+\xE2\x86\x90") != std::string::npos);  // Alt+Left
  CHECK(keys.find("Alt+\xE2\x86\x92") != std::string::npos);  // Alt+Right
  CHECK(keys.find("picker") != std::string::npos);
}

// EVERY Alt binding the app owns must be advertised (the operator's
// finding: the Alt bindings were advertised nowhere — half of them being
// advertised is the same defect). The app registers Alt+Up/Down/Left/Right
// AND Alt+PgUp/PgDn/Home/End (src/main.cpp): the page and home keys are
// lane-scroll bindings too.
static void test_the_keys_line_advertises_every_alt_binding() {
  const std::string keys = nexus::tui::helpKeysLine();
  CHECK(keys.find("Alt+PgUp") != std::string::npos);
  CHECK(keys.find("Alt+PgDn") != std::string::npos);
  CHECK(keys.find("Alt+Home") != std::string::npos);
  CHECK(keys.find("Alt+End") != std::string::npos);
}

// The keys line must NOT claim the PLAIN arrows scroll the view — they are
// the INPUT's (the caret). The plain PgUp/PgDn/Home/End still scroll, so
// those stay advertised.
static void test_the_keys_line_does_not_claim_the_plain_arrows_scroll() {
  const std::string keys = nexus::tui::helpKeysLine();
  CHECK(keys.find("Up/Dn/PgUp/PgDn scroll") == std::string::npos);
  CHECK(keys.find("PgUp/PgDn") != std::string::npos);
  CHECK(keys.find("caret") != std::string::npos);
}

// THE BY-DESIGN NO-OP (the operator's 2026-11-21 note): Alt+Left from the
// MAIN has nothing to go back to (there is no previous lane) — the map
// returns None ✓. A SILENT no-op reads as a broken binding, so the help
// says so.
static void test_the_keys_line_documents_the_alt_left_no_op() {
  const std::string keys = nexus::tui::helpKeysLine();
  CHECK(keys.find("Alt+\xE2\x86\x90") != std::string::npos);  // Alt+Left
  CHECK(keys.find("none") != std::string::npos);
}

// The palette's other two lines (the commands + the tools) stay intact.
static void test_the_palette_lists_the_commands_and_the_tools() {
  const std::string commands = nexus::tui::helpCommandsLine();
  const std::string tools = nexus::tui::helpToolsLine();
  CHECK(commands.find("/compact") != std::string::npos);
  CHECK(commands.find("/models") != std::string::npos);
  CHECK(tools.find("shell") != std::string::npos);
  CHECK(tools.find("read_file") != std::string::npos);
}

int main() {
  test_the_keys_line_advertises_the_alt_family();
  test_the_keys_line_advertises_every_alt_binding();
  test_the_keys_line_does_not_claim_the_plain_arrows_scroll();
  test_the_keys_line_documents_the_alt_left_no_op();
  test_the_palette_lists_the_commands_and_the_tools();

  if (g_failures == 0) {
    std::printf("ALL HELP-TEXT TESTS PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "%d help-text test(s) FAILED\n", g_failures);
  return 1;
}

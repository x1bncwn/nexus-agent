// MiniHighlight: span-level pinning of the opencode-style renderer —
// language roles, diff coloring, markdown structure, subtle-alpha mixing,
// and the data-driven language registry.
#include <cstdio>
#include <string>

#include "tui/mini_highlight.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using namespace nexus;

static bool hasSpan(const StyledText& st, const Color& c,
                    const std::string& text) {
  for (const auto& sp : st.spans())
    if (sp.color.r == c.r && sp.color.g == c.g && sp.color.b == c.b &&
        sp.text.find(text) != std::string::npos)
      return true;
  return false;
}

int main() {
  MiniTheme th;

  // --- cpp: comment, keyword, string, number ------------------------------
  {
    StyledText st = highlightCode("int x = 3; // hi\n", "cpp");
    CHECK(hasSpan(st, th.keyword, "int"));
    CHECK(hasSpan(st, th.number, "3"));
    CHECK(hasSpan(st, th.comment, "// hi"));
  }

  // --- json: keys vs values vs literals -----------------------------------
  {
    StyledText st = highlightCode("{\"role\": \"user\", \"ok\": true}", "json");
    CHECK(hasSpan(st, th.variable, "\"role\""));
    CHECK(hasSpan(st, th.string, "\"user\""));
    CHECK(hasSpan(st, th.keyword, "true"));
  }

  // --- diff: +/- signs and content ----------------------------------------
  {
    StyledText st = highlightCode("+added\n-removed\n ctx\n", "diff");
    CHECK(hasSpan(st, th.diffAdd, "+added"));
    CHECK(hasSpan(st, th.diffDel, "-removed"));
    CHECK(hasSpan(st, th.diffMuted, " ctx"));
  }

  // --- markdown: heading + fenced json routes to the json role ------------
  {
    StyledText st = renderMarkdown("# Title\n\n```json\n{\"a\": 1}\n```\n");
    CHECK(hasSpan(st, th.mdHeading, "# Title"));
    CHECK(hasSpan(st, th.variable, "\"a\""));   // json key inside the fence
    CHECK(hasSpan(st, th.number, "1"));
  }

  // --- markdown inline: code + strong + link ------------------------------
  {
    StyledText st = renderMarkdown("use `x` now **bold** [link](http://x)");
    CHECK(hasSpan(st, th.mdCode, "`x`"));
    CHECK(hasSpan(st, th.mdStrong, "bold"));
    CHECK(hasSpan(st, th.mdLink, "link"));
  }

  // --- subtle mode: 0.6 alpha mixes toward the base ------------------------
  {
    const Color bg{10, 10, 10};
    StyledText st = highlightCode("// c", "cpp", th, &bg, 0.6);
    const Color& want = th.comment;
    const Color mixed((unsigned char)(want.r * 0.6 + bg.r * 0.4),
                      (unsigned char)(want.g * 0.6 + bg.g * 0.4),
                      (unsigned char)(want.b * 0.6 + bg.b * 0.4));
    CHECK(hasSpan(st, mixed, "// c"));
  }

  // --- unknown language: plain, spans intact --------------------------------
  {
    StyledText st = highlightCode("plain text", "definitely-not-a-lang");
    CHECK(st.plain_text().find("plain text") != std::string::npos);
  }

  // --- registry: add a language at runtime, use it by fence + extension ----
  {
    mini_detail::LangSpec spec;
    spec.keywords = {"wibble"};
    spec.lineComment = "//";
    registerLanguage("wib", std::move(spec));
    registerAlias("wibble", "wib");
    StyledText st = highlightCode("wibble x // c", "wib");
    CHECK(hasSpan(st, th.keyword, "wibble"));
    CHECK(hasSpan(st, th.comment, "// c"));
    StyledText viaAlias = highlightCode("wibble()", "wibble");
    CHECK(hasSpan(viaAlias, th.keyword, "wibble"));
  }

  if (failures == 0) std::printf("PASS: test_mini_highlight\n");
  return failures ? 1 : 0;
}

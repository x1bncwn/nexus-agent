// The transcript's ROW SHAPES (the 2026-11-16 child-lane parity, plan
// task 5) — the pure pieces the row-producing painters share, pinned
// WITHOUT a terminal ✓.
//
// "One renderer, many targets": the main transcript and every child lane
// paint their rows through the SAME code ✓ — so the shapes (the arg
// marquee ✓, the result body's collapsed/expanded text ✓, the thinking
// headers ✓) are the SAME for both ✓. These are the pure functions those
// painters share ✓ (src/tui/transcript_layout.h ✓).
//
// Pure logic: no TUI window, no network.
#include "../src/tui/transcript_layout.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

// The painted text of a StyledText (the rows' shapes are TEXT ✓).
static std::string textOf(const nexustui::StyledText& st) {
  std::string out;
  for (const auto& sp : st.spans()) out += sp.text;
  return out;
}

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓).
static std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      out.push_back(text.substr(pos));
      break;
    }
    out.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// True iff some line EXACTLY equals the given line ✓.
static bool hasLine(const std::vector<std::string>& lines,
                    const std::string& want) {
  for (const auto& l : lines)
    if (l == want) return true;
  return false;
}

int main() {
  // 1. THE ARG MARQUEE (the tool call row's label ✓): the ONE identifying
  //    field per tool ✓ — the shell's command ✓, a file's path ✓, a
  //    glob's pattern ✓. A shape the marquee doesn't render shows as BARE
  //    "name" ✓ (the live report ✓).
  CHECK(nexus::toolArgMarquee("shell",
                              "{\"bin\":\"sh\",\"args\":[\"-c\",\"echo hi\"]}") ==
        "sh -c echo hi");
  CHECK(nexus::toolArgMarquee("read_file", "{\"path\":\"src/main.cpp\"}") ==
        "src/main.cpp");
  CHECK(nexus::toolArgMarquee("glob", "{\"pattern\":\"*.md\"}") == "*.md");
  CHECK(nexus::toolArgMarquee("grep", "{\"pattern\":\"needle\"}") == "needle");
  // An unknown tool renders NO marquee ✓ (the row shows the bare name ✓).
  CHECK(nexus::toolArgMarquee("think", "{\"thought\":\"x\"}").empty());

  // 2. THE RESULT BODY (collapsed ✓ / expanded ✓) — the main's fold ✓ and
  //    the lane's are the same function ✓ (the parity ✓).
  {
    const std::string shellOut =
        "{\"exit_code\":0,\"stdout\":\"one\\ntwo\\nthree\\nfour\\nfive\\n\","
        "\"stderr\":\"\"}";
    const std::string collapsed = textOf(nexus::buildResultBody(
        "shell", shellOut, false, /*expanded=*/false, std::string()));
    const std::string expanded = textOf(nexus::buildResultBody(
        "shell", shellOut, false, /*expanded=*/true, std::string()));
    // Typed ✓ — the bodies carry the fixture's OWN stdout lines as exact
    // elements ✓ (the first line in the collapsed form ✓, the last in
    // the expanded form ✓). The elision/collapse hints' WORDING is the
    // product's ✓ never pinned ✓ (degraded — the exact lines ARE the
    // carriers ✓; a size relationship does NOT hold: the hint is longer
    // than the two lines it omits ✓).
    CHECK(hasLine(splitLines(collapsed), "one"));
    CHECK(hasLine(splitLines(expanded), "five"));
    // The EMPTY forms ✓.
    CHECK(textOf(nexus::buildResultBody("shell", "", false, false,
                                        std::string())) == "(no output)");
    CHECK(textOf(nexus::buildResultBody("shell", "", true, false,
                                        std::string())) == "(error)");
    // THE SETTLED ROW (a job that finished ✓) rides its own row ✓.
    CHECK(textOf(nexus::buildResultBody("shell", shellOut, false, false,
                                        "background job shell-1 — done")) ==
          "background job shell-1 — done");
  }

  // 3. THE THINKING HEADERS (the live ✓ + the settled ✓ — the form the
  //    lane's settled block carries ✓ (the parity ✓)).
  {
    const auto [icon, label] = nexus::buildThinkHeaderLive("", 1200, 0);
    CHECK(!icon.empty());
    CHECK(label == "Thinking · 1.2K tok");
    const auto [icon2, label2] = nexus::buildThinkHeaderLive("the title", 12, 3);
    CHECK(label2 == "Thinking: the title · 12 tok");
    // The settled form: collapsed ✓ / expanded ✓ — the disclosure marker
    // flips ✓ (opencode's ± ✓).
    CHECK(nexus::buildThinkHeaderDone("", 0.138f, false) == "∴ + Thought: 138ms");
    CHECK(nexus::buildThinkHeaderDone("", 0.138f, true) == "∴ - Thought: 138ms");
    CHECK(nexus::buildThinkHeaderDone("a title", 61.0f, false) ==
          "∴ + Thought: a title · 1m 1s");
    // An UNKNOWN duration (a legacy row ✓) omits the timer ✓ — it never
    // paints a fake 0ms ✓.
    CHECK(nexus::buildThinkHeaderDone("t", -1.0f, false) == "∴ + Thought: t");
  }

  // 4. THE DURATION FORMAT (opencode's locale ✓) — the lane's duration is
  //    REAL ✓ (the child's first reasoning delta → its settle ✓).
  CHECK(nexus::opencodeDuration(0.138f) == "138ms");
  CHECK(nexus::opencodeDuration(1.5f) == "1.5s");
  CHECK(nexus::opencodeDuration(61.0f) == "1m 1s");
  CHECK(nexus::opencodeDuration(3661.0f) == "1h 1m");

  // 5. THE PREVIEW FOLD (the collapsed result ✓): three lines shown ✓, the
  //    rest counted ✓.
  {
    const nexus::ResultPreview pv = nexus::toolResultPreview(
        "{\"exit_code\":0,\"stdout\":\"a\\nb\\nc\\nd\\ne\\n\"}", false);
    CHECK(pv.text == "a\nb\nc");
    CHECK(pv.hidden == 2);
    CHECK(!pv.error);
    // A non-zero exit is an ERROR ✓.
    const nexus::ResultPreview err = nexus::toolResultPreview(
        "{\"exit_code\":2,\"stdout\":\"\"}", false);
    CHECK(err.error);
  }

  // 6. THE LANE'S LIVE BODY — THE MAIN'S INPUT (the 2026-11-19 parity fix ✓).
  //
  // The lane's live body is the FULL buffer ✓ — byte-identical to the main's
  // input ✓ (the main's body is uncapped ✓ — AGENTS.md: "FULL live markdown
  // (no tail cap)" ✓). The lane used to WINDOW it (the last 60 lines / 16 KiB
  // + the "…[earlier text hidden]" marker ✓) — that broke the 1:1 parity ✓
  // (the parent's body NEVER carries the marker ✓) AND the shared painter's
  // amortization cache ✓ (it keys on a byte OFFSET into the body ✓ and
  // assumes append-only growth ✓ — a moving cut point shifts the content
  // under a constant length ✓ → the lane's body freezes or garbles ✓ once
  // the cut engages ✓).
  {
    std::string big;
    for (int i = 0; i < 200; ++i)
      big += "lane line " + std::to_string(i) + "\n";
    // The FULL buffer passes through UNTOUCHED ✓ (no marker ✓ — no cut ✓).
    CHECK(nexus::laneLiveBody(big) == big);
    // NO MARKER ✓ — the parent never shows one ✓ — SUBSUMED by the exact
    // equality above ✓ (the body is byte-identical to the fixture ✓ —
    // the marker can never ride ✓; the substring-absence pin is retired
    // per the campaign rule ✓).
    // APPEND-ONLY ✓: the painter reads the body as "the cached prefix + the
    // new bytes" ✓ — a window would break that ✓.
    const std::string grown = big + "one more line\n";
    CHECK(nexus::laneLiveBody(grown).size() == grown.size());
    CHECK(nexus::laneLiveBody(grown).compare(0, big.size(), big) == 0);
  }

  // 7. THE LANE'S LIVE BODY — THE BYTE DIMENSION (the 2026-11-22 bundle,
  //    Task 5).
  //
  // A CHARACTERIZATION case (the helper is already correct ✓ — it pins the
  // contract against a future regression ✓): the case above is ~2.8 KiB —
  // UNDER the old 16 KiB window's cut — so a regression that re-introduced
  // the cut would still pass it ✓. This one is OVER 16 KiB ✓ (64 KiB ✓).
  //
  // The assertions are STRUCTURAL (the operator's rule: no string matching
  // in the tests ✓): the body passes through UNTOUCHED ✓ — the same SIZE
  // ✓ and the same BYTES ✓. A cut (or a marker) would change the size or
  // the bytes ✓, so no prose assertion is needed ✓.
  {
    std::string huge;
    huge.reserve(64 * 1024 + 64);
    for (int i = 0; i < 4096; ++i)
      huge += "lane parity line " + std::to_string(i) + "\n";
    CHECK(huge.size() > 16 * 1024);  // the case is OVER the old cut ✓
    const std::string& out = nexus::laneLiveBody(huge);
    CHECK(out.size() == huge.size());   // no cut ✓
    CHECK(out == huge);                 // byte-identical ✓ (no marker ✓)
  }

  if (failures == 0) std::printf("transcript_layout: all passed\n");
  return failures == 0 ? 0 : 1;
}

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

/// Trailing-space trim ✓ (the padded split halves ✓).
static std::string trimEnd(std::string s) {
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s;
}

/// The border lead ✓ — U+2503 is THREE UTF-8 bytes ✓ (a char literal
/// cannot hold it ✓ — the byte comparison is the precise form ✓).
static bool hasBorder(const std::string& l) {
  return l.size() >= 3 && (unsigned char)l[0] == 0xE2 &&
         (unsigned char)l[1] == 0x94 && (unsigned char)l[2] == 0x83;
}

/// Parse a numbered diff segment ✓: "<num> <sign><content>" — the num
/// field is right-aligned ✓ (leading spaces skipped ✓) and EXACTLY one
/// separator space follows ✓ (the raw line's own leading space becomes
/// the context SIGN ✓). `end` bounds the content ✓ — the SPLIT line's
/// LEFT half must stop at the divider ✓ (the scans stay inside the
/// segment ✓). ok=false on a shape mismatch ✓.
struct Side {
  int num = 0;
  char sign = ' ';
  std::string content;
  bool ok = false;
};
static Side parseSide(const std::string& line, std::size_t from,
                      std::size_t end = std::string::npos) {
  Side s;
  std::size_t i = from;
  while (i < line.size() && (end == std::string::npos || i < end) &&
         line[i] == ' ')
    ++i;
  const std::size_t d0 = i;
  while (i < line.size() && (end == std::string::npos || i < end) &&
         line[i] >= '0' && line[i] <= '9')
    ++i;
  if (i == d0) return s;
  s.num = std::stoi(line.substr(d0, i - d0));
  if (i >= line.size() || (end != std::string::npos && i >= end) ||
      line[i] != ' ')
    return s;  // one separator ✓
  ++i;
  if (i >= line.size() || (end != std::string::npos && i >= end)) return s;
  s.sign = line[i];
  s.content = line.substr(
      i + 1,
      end == std::string::npos ? std::string::npos : end - (i + 1));
  s.ok = true;
  return s;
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
  // THE RANGE SUFFIX ✓ (the 2026-12-28 opencode parity — "implement
  // all"): offset+limit → the fixture's OWN ":260-339" ✓ (260+80-1 ✓);
  // a start alone → open-ended ✓; a count alone → from line 1 ✓;
  // neither → the bare path ✓ (pinned above ✓).
  CHECK(nexus::toolArgMarquee(
            "read_file",
            "{\"path\":\"f.txt\",\"offset_line\":260,\"limit\":80}") ==
        "f.txt:260-339");
  CHECK(nexus::toolArgMarquee("read_file",
                              "{\"path\":\"f.txt\",\"offset_line\":260}") ==
        "f.txt:260-");
  CHECK(nexus::toolArgMarquee("read_file",
                              "{\"path\":\"f.txt\",\"max_lines\":50}") ==
        "f.txt:1-50");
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

  // 8. THE NUMBERED DIFF BODY ✓ (the 2026-12-28 opencode parity —
  // "implement all"): the summary line stays bare ✓; the file headers +
  // the hunk header carry the border but NO number ✓; the content lines
  // are numbered from the @@ seed ✓ (ctx 1, del 2, ins 2 — the fixture's
  // OWN values ✓ — parsed fields, no substring matching ✓). The width
  // (> 120) switches the body to the SPLIT geometry ✓ (the del/ins pair
  // across the divider at its FIXED column ✓).
  {
    const std::string diff =
        "Edited f.txt (1 occurrence replaced)\n"
        "--- a/f.txt\n+++ b/f.txt\n@@ -1,3 +1,3 @@\n ctx\n-old\n+new\n";
    const std::string body = textOf(nexus::buildResultBody(
        "edit_file", diff, false, /*expanded=*/true, std::string(), 0));
    const auto lines = splitLines(body);
    // 8 = the fixture's 7 lines + the expanded form's collapse hint ✓
    // (the hint's WORDING is the product's ✓ never pinned ✓).
    CHECK(lines.size() == 8);
    if (lines.size() == 8) {
      // The summary = the fixture's OWN first line ✓.
      CHECK(lines[0] == "Edited f.txt (1 occurrence replaced)");
      // The file headers + hunk: border ✓, NO number ✓ (the parse fails
      // at the number field ✓ — a non-digit follows the border ✓; the
      // border "┃ " is FOUR BYTES ✓ — the field starts at 4 ✓).
      for (int li = 1; li <= 3; ++li) {
        CHECK(hasBorder(lines[li]));
        CHECK(!parseSide(lines[li], 4).ok);
      }
      // ctx/del/ins: numbered from the @@ seed ✓ (parsed).
      const Side c = parseSide(lines[4], 4);
      const Side d = parseSide(lines[5], 4);
      const Side i2 = parseSide(lines[6], 4);
      CHECK(c.ok && c.num == 1 && c.sign == ' ' && c.content == "ctx");
      CHECK(d.ok && d.num == 2 && d.sign == '-' && d.content == "old");
      CHECK(i2.ok && i2.num == 2 && i2.sign == '+' && i2.content == "new");
    }
    // THE SPLIT GEOMETRY ✓ (width 200 → the divider at COLUMN 98 =
    // BYTE 100 ✓ — the 4-byte border + the 96-byte left half ✓): the
    // del+ins pair into ONE run line ✓ (6 lines total ✓); the context
    // line still spans ✓.
    const std::string bodyW = textOf(nexus::buildResultBody(
        "edit_file", diff, false, /*expanded=*/true, std::string(), 200));
    const auto wlines = splitLines(bodyW);
    // 7 = 6 rendered lines (the del+ins PAIR into one run ✓) + the
    // collapse hint ✓.
    CHECK(wlines.size() == 7);
    if (wlines.size() == 7) {
      const std::string& run = wlines[5];
      const std::size_t div = run.find("│");  // the delimiter scan ✓
      CHECK(div == 100);
      const Side left = parseSide(run, 4, div);  // bounded at the divider ✓
      const Side right = parseSide(run, div + 3);  // "│" = 3 bytes ✓
      CHECK(left.ok && left.num == 2 && left.sign == '-' &&
            trimEnd(left.content) == "old");
      CHECK(right.ok && right.num == 2 && right.sign == '+' &&
            trimEnd(right.content) == "new");
      const Side c = parseSide(wlines[4], 4);
      CHECK(c.ok && c.num == 1 && c.sign == ' ' && c.content == "ctx");
    }
  }

  if (failures == 0) std::printf("transcript_layout: all passed\n");
  return failures == 0 ? 0 : 1;
}

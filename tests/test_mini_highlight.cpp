// MiniHighlight: span-level pinning of the opencode-style renderer —
// language roles, diff coloring, markdown structure, subtle-alpha mixing,
// and the data-driven language registry.
#include <cstdio>
#include <cstddef>
#include <string>
#include <vector>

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

/// A span with the given color EXACTLY carrying the given text ✓ (the
/// parsed-element equality — the tokens are the fixture's OWN source
/// text ✓; the substring search is retired per the campaign rule ✓).
static bool hasSpan(const StyledText& st, const Color& c,
                    const std::string& text) {
  for (const auto& sp : st.spans())
    if (sp.color.r == c.r && sp.color.g == c.g && sp.color.b == c.b &&
        sp.text == text)
      return true;
  return false;
}

/// The rendered text of a StyledText ✓.
static std::string textOf(const StyledText& st) {
  std::string out;
  for (const auto& sp : st.spans()) out += sp.text;
  return out;
}

/// Splits text into lines ✓ (delimiter COMPUTATION ✓ — not an assertion).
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

  // --- diff: the NUMBERED BLOCK (the 2026-12-28 opencode parity) ---------
  {
    StyledText st = highlightCode("+added\n-removed\n ctx\n", "diff");
    // The role coloring survives ✓ — the raw lines are STILL the role
    // spans ✓ (the numbers/border are the adjacent muted spans ✓).
    CHECK(hasSpan(st, th.diffAdd, "+added"));
    CHECK(hasSpan(st, th.diffDel, "-removed"));
    CHECK(hasSpan(st, th.diffMuted, " ctx"));
    // THE NUMBERING ✓ (parsed fields ✓ — no substring matching ✓): no @@
    // header → the counters start at 1 ✓; the ins takes the NEW counter
    // ✓, the del the OLD ✓, the context the shared one ✓ (the fixture's
    // own values ✓); the border "┃ " leads every line ✓.
    const auto lines = splitLines(textOf(st));
    CHECK(lines.size() == 3);
    if (lines.size() == 3) {
      for (const auto& l : lines)
        CHECK(hasBorder(l) && l.size() >= 4 && l[3] == ' ');
      // The border "┃ " is FOUR BYTES ✓ (U+2503 = 3 + the space) — the
      // number field starts at byte 4 ✓.
      const Side a = parseSide(lines[0], 4);
      const Side b = parseSide(lines[1], 4);
      const Side c = parseSide(lines[2], 4);
      CHECK(a.ok && a.num == 1 && a.sign == '+' && a.content == "added");
      CHECK(b.ok && b.num == 1 && b.sign == '-' && b.content == "removed");
      CHECK(c.ok && c.num == 2 && c.sign == ' ' && c.content == "ctx");
    }
  }
  {
    // THE SPLIT VIEW ✓ (width > 120 — opencode's auto rule ✓): the
    // del/ins run pairs across the divider ✓ — OLD left ✓, NEW right ✓.
    // Width 200 → avail 193 → halves 96/96 → the divider sits at COLUMN
    // 98 ✓ = BYTE offset 100 ✓ (the 4-byte border + the 96-byte left
    // half ✓ — the halves pad to their columns ✓). The context line
    // spans the width ✓ (its content equality proves the divider's
    // absence ✓).
    StyledText st = highlightCode("+added\n-removed\n ctx\n", "diff",
                                  MiniTheme(), nullptr, 1.0, 200);
    const auto lines = splitLines(textOf(st));
    // The del+ins PAIR into ONE run line ✓ — the fixture renders as the
    // run + the context line ✓ (2 lines ✓).
    CHECK(lines.size() == 2);
    if (lines.size() == 2) {
      const std::string& run = lines[0];
      const std::size_t div = run.find("│");  // the delimiter scan ✓
      CHECK(div == 100);
      const Side left = parseSide(run, 4, div);  // bounded at the divider ✓
      const Side right = parseSide(run, div + 3);  // "│" = 3 bytes ✓
      CHECK(left.ok && left.num == 1 && left.sign == '-' &&
            trimEnd(left.content) == "removed");
      CHECK(right.ok && right.num == 1 && right.sign == '+' &&
            trimEnd(right.content) == "added");
      const Side c = parseSide(lines[1], 4);
      CHECK(c.ok && c.num == 2 && c.sign == ' ' && c.content == "ctx");
    }
  }
  {
    // THE UNIFIED WRAP ✓ — a line longer than the width wraps ✓; the
    // continuation rows carry the gutter's indent ✓. Structural pins ✓:
    // the first row leads with the border ✓; the continuations lead with
    // the gutter's spaces (no border ✓); every row fits the width ✓; the
    // chunks reassemble to the fixture's own line ✓.
    const std::string longLine =
        "+the quick brown fox jumps over the lazy dog again and again";
    StyledText st = highlightCode(longLine + "\n", "diff", MiniTheme(),
                                  nullptr, 1.0, 60);
    const auto lines = splitLines(textOf(st));
    CHECK(lines.size() > 1);
    for (const auto& l : lines)
      CHECK(nexustui::utf8_display_width(l) <= 60);
    if (lines.size() > 1) {
      CHECK(hasBorder(lines[0]));
      // ONE numbered row → maxDigits 1 → the gutter = "┃ " + "1 " = 4
      // cells ✓ — the continuations indent by exactly that ✓.
      for (std::size_t k = 1; k < lines.size(); ++k) {
        CHECK(!hasBorder(lines[k]));
        std::size_t i = 0;
        while (i < lines[k].size() && lines[k][i] == ' ') ++i;
        CHECK(i == 4);
      }
      // The reassembly ✓ — the chunks equal the fixture's line ✓.
      std::string rejoined = lines[0].substr(6);  // the border (4 bytes) + "1 "
      for (std::size_t k = 1; k < lines.size(); ++k)
        rejoined += lines[k].substr(4);
      CHECK(rejoined == longLine);
    }
    // width ≤ 0 (unknown) → NO wrap ✓ (one row per line ✓).
    StyledText st0 = highlightCode(longLine + "\n", "diff");
    CHECK(splitLines(textOf(st0)).size() == 1);
  }
  {
    // THE WRAP IS CELL-BASED ✓ — a multi-byte line of 1-cell codepoints
    // wraps at the CELL column ✓ (a byte-based wrap would cut a third as
    // early ✓ — the full first row proves the cell rule ✓).
    std::string multi = "+";
    for (int i = 0; i < 40; ++i) multi += "\xC3\xA9";  // 41 cells, 81 bytes
    StyledText st = highlightCode(multi + "\n", "diff", MiniTheme(),
                                  nullptr, 1.0, 40);
    const auto lines = splitLines(textOf(st));
    CHECK(lines.size() == 2);
    if (lines.size() == 2) {
      // gutter 4 + the full 36-cell content column ✓.
      CHECK(nexustui::utf8_display_width(lines[0]) == 40);
      CHECK(nexustui::utf8_display_width(lines[1]) == 4 + 5);
    }
  }
  {
    // THE SPLIT FIT IS CELL-BASED ✓ — the divider's CELL column stays
    // fixed across runs of differing multi-byte content ✓ (byte-based
    // padding shifts it ✓).
    StyledText st = highlightCode("-\xC3\xA9\n+\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\n"
                                  "-\xC3\xA9\xC3\xA9\n+x\n ctx\n",
                                  "diff", MiniTheme(), nullptr, 1.0, 200);
    const auto lines = splitLines(textOf(st));
    CHECK(lines.size() == 3);  // two runs + the context line ✓
    int dividerCol = -1;
    bool allEqual = true;
    for (std::size_t k = 0; k + 1 < lines.size(); ++k) {
      const std::size_t div = lines[k].find("\xE2\x94\x82");  // "│" scan ✓
      if (div == std::string::npos) {
        allEqual = false;
        break;
      }
      const int col = nexustui::utf8_display_width(lines[k].substr(0, div));
      if (dividerCol < 0) dividerCol = col;
      else if (col != dividerCol) allEqual = false;
    }
    CHECK(allEqual);
    CHECK(dividerCol == 98);  // the border (2) + the left half (96) ✓
  }

  // --- markdown: heading + fenced json routes to the json role ------------
  {
    StyledText st = renderMarkdown("# Title\n\n```json\n{\"a\": 1}\n```\n");
    CHECK(hasSpan(st, th.mdHeading, "Title"));  // the marker is STRIPPED
    CHECK(hasSpan(st, th.variable, "\"a\""));   // json key inside the fence
    CHECK(hasSpan(st, th.number, "1"));
  }

  // --- markdown heading: the marker is stripped, the TEXT renders ----------
  // (the 2026-12-26 full-rendering fix — the operator's report: "## tags not
  // being parsed". The old shape painted the LITERAL "# Title" bold+tinted;
  // the heading TEXT now renders bold+tinted and the hashes do not.)
  {
    StyledText st = renderMarkdown("## Objective\n\nbody\n");
    bool heading = false;
    for (const auto& sp : st.spans())
      if (sp.color.r == th.mdHeading.r && sp.color.g == th.mdHeading.g &&
          sp.color.b == th.mdHeading.b && sp.bold && sp.text == "Objective")
        heading = true;
    CHECK(heading);
    // Typed ✓ — the marker is stripped: the full render is EXACT ✓ (the
    // fixture's own heading text + body, the renderer's trailing-trim
    // shape — the file's established exact-render precedent ✓).
    CHECK(st.plain_text() == "Objective\n\nbody");
    // A hash with NO space is not a heading (the commonmark boundary — the
    // existing guard): it stays prose, verbatim.
    CHECK(renderMarkdown("#hashtag\n").plain_text() == "#hashtag");
    // Bare hashes are prose too (no crash, verbatim).
    CHECK(renderMarkdown("#\n##").plain_text() == "#\n##");
  }

  // --- appendSpans: the FLAGS survive the append ---------------------------
  // (the 2026-12-13 ledger's deferred observation, closed 2026-12-26: the
  // old copy took text+color and DROPPED bold — every markdown row in the
  // app rendered the heading/strong roles by color only.)
  {
    StyledText src = renderMarkdown("**strong** and plain");
    StyledText dst;
    appendSpans(dst, src);
    bool sawBold = false;
    for (const auto& sp : dst.spans())
      if (sp.bold && sp.text == "strong") sawBold = true;
    CHECK(sawBold);
    bool sawPlain = false;
    for (const auto& sp : dst.spans())
      if (!sp.bold && sp.text == " and plain") sawPlain = true;
    CHECK(sawPlain);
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
    // Typed ✓ — the unknown language passes the fixture's OWN text
    // through EXACT ✓.
    CHECK(st.plain_text() == "plain text");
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

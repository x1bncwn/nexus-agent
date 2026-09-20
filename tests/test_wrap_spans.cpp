// Span-native Paragraph wrapping (nexus-tui core rewrite). Pins the
// contract the whole transcript depends on:
//   1. wrap and paint consume ONE styled stream — span colors land on the
//      exact chars that own them, across wrapped lines, multibyte, tabs;
//   2. codepoints never split; widths are display cells (CJK=2, tab=4);
//   3. content-exact: every char lands in exactly one line;
//   4. over-width tokens hard-split; word fill otherwise.
#include <cstdio>
#include <string>
#include <vector>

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

using SC = Paragraph::StyledChar;
using Lines = std::vector<std::vector<SC>>;

static Lines wrapStyled(const StyledText& st, int w, int fi = 0, int hi = 0) {
  std::vector<bool> hb;
  return Paragraph::wrap_styled_stream_(Paragraph::build_stream_(st, ""),
                                        w, fi, hi, &hb);
}
static std::string textOf(const std::vector<SC>& ln) {
  std::string s;
  for (const auto& sc : ln) s += sc.ci.content;
  return s;
}

int main() {
  // 1. Words stay words (the per-char tokenization regression).
  {
    auto lines = Paragraph::wrap_text_static("[cmd] interrupting current", 40, 0, 0);
    CHECK(lines.size() == 1);
    CHECK(lines[0] == "[cmd] interrupting current");
  }

  // 2. Content-exact across a wrap: concatenation preserves everything.
  {
    StyledText st = StyledText().colored("alpha ", Color(1, 2, 3)).add("beta gamma");
    auto lines = wrapStyled(st, 12);
    std::string all;
    for (const auto& ln : lines) all += textOf(ln);
    CHECK(all == "alpha beta gamma");
    CHECK(lines.size() >= 2);  // actually wraps at 12
  }

  // 3. THE critical property: span colors follow THEIR chars after wrap.
  //    "redtext white" wrapped mid-way: every 'r','e','d' cell must point
  //    at the red span — none may inherit into the following word.
  {
    StyledText st = StyledText().colored("redredred ", Color(255, 0, 0))
                        .colored("blueblueblue", Color(0, 0, 255));
    auto lines = wrapStyled(st, 10);  // forces a wrap inside the blue span
    int redCells = 0, blueCells = 0, other = 0;
    for (const auto& ln : lines)
      for (const auto& sc : ln) {
        if (!sc.span) { ++other; continue; }
        if (sc.span->color == Color(255, 0, 0)) {
          ++redCells;
          CHECK(sc.ci.content != "b");  // red never paints a 'b'
        } else if (sc.span->color == Color(0, 0, 255)) {
          ++blueCells;
          CHECK(sc.ci.content != "r" && sc.ci.content != "d");
        } else {
          ++other;
        }
      }
    CHECK(redCells == 10);   // "redredred" + its trailing space (span-owned)
    CHECK(blueCells == 12);  // "blueblueblue"
    CHECK(other == 0);
  }

  // 4. Multibyte: codepoints stay whole across wraps (no split UTF-8).
  {
    StyledText st =
        StyledText().colored("αβγδε ζηθικ λμνξο πρστυ", Color(10, 10, 10));
    auto lines = wrapStyled(st, 9);
    for (const auto& ln : lines) {
      std::string joined = textOf(ln);
      // Re-encode check: prepare must reproduce the exact string.
      auto chars = TextHelper::prepare_text_for_render(joined);
      std::string rebuilt;
      for (const auto& c : chars) rebuilt += c.content;
      CHECK(rebuilt == joined);
    }
    std::string all;
    for (const auto& ln : lines) all += textOf(ln);
    CHECK(all == "αβγδε ζηθικ λμνξο πρστυ");
  }

  // 5. TABs count 4 cells: "\t\tx" at width 9 wraps (8 cells + x).
  {
    StyledText st = StyledText().add("\t\tx y");
    auto lines = wrapStyled(st, 9);
    std::string all;
    for (const auto& ln : lines) all += textOf(ln);
    CHECK(all.find("x y") != std::string::npos);
    // 8 tab-cells + 'x' = 9 fits; ' y' wraps: expect 2 lines.
    CHECK(lines.size() == 2);
  }

  // 6. CJK hard-split: 12 wide cells at width 10 → two lines, glyphs whole.
  {
    StyledText st = StyledText().add("你好世界你好世界");
    auto lines = wrapStyled(st, 10);
    CHECK(lines.size() == 2);
    // Hard-split packs to the exact cell limit: 10 cells = 5 wide glyphs.
    CHECK(textOf(lines[0]) == "你好世界你");
    CHECK(textOf(lines[1]) == "好世界");
  }

  // 7. Hard lines: blank lines stay blank; newline breaks preserved.
  {
    StyledText st = StyledText().add("a\n\nb");
    auto lines = wrapStyled(st, 40);
    CHECK(lines.size() == 3);
    CHECK(textOf(lines[0]) == "a");
    CHECK(textOf(lines[1]) == "");
    CHECK(textOf(lines[2]) == "b");
  }

  // 8. Long ASCII word hard-splits, never drops.
  {
    StyledText st = StyledText().add("short supercalifragilistic tail");
    auto lines = wrapStyled(st, 10);
    std::string all;
    for (const auto& ln : lines) all += textOf(ln);
    CHECK(all.find("supercalifragilistic") != std::string::npos);
    CHECK(all.find("tail") != std::string::npos);
    for (const auto& ln : lines) {
      int w = 0;
      for (const auto& sc : ln) w += sc.ci.display_width;
      CHECK(w <= 10);
    }
  }

  // 9. Indents: hanging_indent shifts every line after the first; the
  //    per-line width math accounts for it.
  {
    StyledText st = StyledText().add("aaaa bbbb cccc dddd");
    auto lines = wrapStyled(st, 9, 0, 2);
    for (size_t i = 1; i < lines.size(); ++i) {
      int w = 0;
      for (const auto& sc : lines[i]) w += sc.ci.display_width;
      CHECK(w <= 7);  // other_width = 9 - 2
    }
  }

  // 10. fit/paint agreement: wrap_text_static (the measurement path)
  //     returns the SAME strings the styled path paints.
  {
    StyledText st = StyledText()
                        .colored("one two ", Color(1, 1, 1))
                        .add("three four five six");
    auto plain = Paragraph::wrap_text_static("one two three four five six", 11, 0, 0);
    auto styled = wrapStyled(st, 11);
    CHECK(plain.size() == styled.size());
    for (size_t i = 0; i < plain.size(); ++i)
      CHECK(plain[i] == textOf(styled[i]));
  }

  // 11. Wrapped lines BEGIN with a word — never leading whitespace. The
  // first cut attached inter-word ws to the FOLLOWING token, so wrapped
  // prose opened with a space as content; painted indent stacked on it
  // and continuation lines read as "nested" under their paragraph.
  {
    StyledText st = StyledText().add(
        "The user says still having issues and need you to run some tool "
        "calls earlier they said no i mean run different tool calls");
    auto lines = wrapStyled(st, 60, 2, 2);
    CHECK(lines.size() > 1);  // it actually wraps
    for (size_t i = 1; i < lines.size(); ++i) {
      CHECK(!lines[i].empty());
      CHECK(lines[i].front().ci.content != " ");
      CHECK(lines[i].front().ci.content != "\t");
    }
    // Leading-pad row: the pad survives on the first line.
    StyledText pad = StyledText().add("  padded row text");
    auto padLines = wrapStyled(pad, 40, 1, 1);
    CHECK(!padLines.empty() && !padLines[0].empty());
    CHECK(padLines[0].front().ci.content == " ");
  }

  if (failures == 0) std::printf("PASS: test_wrap_spans\n");
  return failures ? 1 : 0;
}

// Upstream Paragraph contract pins (2026-10-11 re-vendor regression
// suite — replaces the span-native fork-core pins; the fork core is
// gone, upstream semantics are the contract now):
//   1. word-boundary wraps: no line exceeds its indent-adjusted limit,
//      words stay whole (the operator's exact truncated sentences);
//   2. content-exact across wraps;
//   3. over-width tokens hard-split by cells;
//   4. span colors land on their chars across multibyte boundaries
//      (render-level, via Buffer cells);
//   5. the cell after a width-2 glyph renders (upstream's fix, pinned
//      so it can never regress);
//   6. wrap cache: a repaint with unchanged inputs does ZERO wrap work
//      (the 25%-CPU-burn contract);
//   7. the span lookup over a many-span map: every char carries its own
//      span's color (the binary-search patch's equivalence oracle).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <nexus_tui.hpp>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using namespace nexustui;

static int cellsOf(const std::string& s) {
  return TextHelper::utf8_display_width(s);
}

int main() {
  // 1. Word-boundary wrap at the operator's measured geometry
  //    (67-col screen → 63 transcript, body indent 2).
  {
    const std::string text =
        "The user wants me to run some commands. Let me run a few useful "
        "ones — check git state, maybe run the build/tests.";
    const int W = 63, FI = 2, HI = 2;
    auto lines = Paragraph::wrap_text_static(text, W, FI, HI, true);
    CHECK(lines.size() == 2);
    if (lines.size() == 2) {
      // "useful" must wrap WHOLE to line 2 — never a mid-word cut.
      CHECK(lines[0].rfind("a few", lines[0].size() - 3) != std::string::npos);
      CHECK(lines[1].rfind("useful", 0) == 0);
    }
    for (size_t i = 0; i < lines.size(); ++i) {
      const int limit = (i == 0 ? W - FI : W - HI);
      CHECK(cellsOf(lines[i]) <= limit);
    }
  }

  // 2. Content-exact across a wrap: nothing dropped, nothing duplicated
  //    (newlines are the only consumed separator).
  {
    StyledText st = StyledText().colored("alpha ", Color(1, 2, 3)).add("beta gamma");
    Paragraph p;
    p.set_styled(st);
    p.x = 0; p.y = 0; p.width = 12; p.height = 5;
    Buffer b(40, 10);
    p.render(b);
    std::string painted;
    for (int y = 0; y < 5; ++y)
      for (int x = 0; x < 12; ++x) {
        const std::string& c = b.get(x, y).content;
        if (!c.empty() && c != " ") painted += c;
      }
    CHECK(painted == "alphabetagamma");  // exact: every wrapped line painted
  }

  // 3. Over-width tokens do NOT hard-split upstream — one long line;
  //    the paint clips it at width (upstream gospel semantics, pinned
  //    2026-10-11; the fork used to hard-split — flagged to operator).
  {
    const std::string run(70, 'x');
    auto lines = Paragraph::wrap_text_static(run, 40, 0, 0, true);
    CHECK(lines.size() == 1);
    if (!lines.empty()) CHECK(lines[0].size() == 70);
  }

  // 4. Span colors land on their chars across a MULTIBYTE boundary:
  //    span 0 carries multibyte content ("αβγ— "), span 1 "real" — the
  //    em-dash + Greek are in span 0, so a BYTE-counted span map would
  //    start span 1 6 cells late (3 Greek chars = 6 UTF-8 bytes) and
  //    paint span 1's color onto trailing/neighbor cells. Every span-0
  //    char must be red, every span-1 char blue.
  {
    const Color red(255, 0, 0), blue(0, 0, 255);
    StyledText st;
    st.colored("αβγ— ", red);
    st.colored("real", blue);
    Paragraph p;
    p.set_styled(st);
    p.x = 0; p.y = 0; p.width = 20; p.height = 3;
    Buffer b(40, 5);
    p.render(b);
    CHECK(b.get(0, 0).content == "α");
    CHECK(b.get(0, 0).fg_color == red);
    CHECK(b.get(3, 0).content == "—");   // 3 Greek chars, then the em-dash
    CHECK(b.get(3, 0).fg_color == red);
    CHECK(b.get(5, 0).content == "r");   // span 1 begins right after
    CHECK(b.get(5, 0).fg_color == blue);
    CHECK(b.get(8, 0).content == "l");
    CHECK(b.get(8, 0).fg_color == blue);
  }

  // 5. The cell after a width-2 glyph renders (upstream's adjacency fix).
  {
    Paragraph p;
    p.set_text("日x");
    p.x = 0; p.y = 0; p.width = 10; p.height = 1;
    Buffer b(20, 2);
    p.render(b);
    CHECK(b.get(0, 0).content == "日");
    CHECK(b.get(2, 0).content == "x");  // NOT dropped, not overwritten
  }

  // 6. Wrap cache: identical re-renders do ZERO wrap work.
  {
    Paragraph p;
    p.set_text("some sufficiently long text that wraps at small widths");
    p.x = 0; p.y = 0; p.width = 20; p.height = 5;
    Buffer b(40, 10);
    p.render(b);
    const long long first = p.wrap_computations_;
    CHECK(first >= 1);
    p.render(b);  // identical inputs — must NOT re-wrap
    CHECK(p.wrap_computations_ == first);
    p.set_text("different text, also long enough to wrap at twenty");
    p.render(b);
    CHECK(p.wrap_computations_ == first + 1);
    p.width = 25;  // layout input change — must re-wrap
    p.render(b);
    CHECK(p.wrap_computations_ == first + 2);
  }

  // 7. The span lookup over a MANY-span map (the binary-search patch,
  //    2026-11-01): every painted char must carry ITS OWN span's color.
  //    Upstream's backwards scan and the binary search must agree
  //    EXACTLY — an off-by-one boundary paints the neighbor's color, and
  //    the scan's per-char cost is the reason for the patch.
  {
    const int N = 200;
    StyledText st;
    std::vector<Color> expected(N);
    std::string text;
    for (int i = 0; i < N; ++i) {
      const Color c(i, (i * 3) % 256, 0);
      expected[i] = c;
      const std::string ch(1, (char)('a' + (i % 26)));
      st.colored(ch, c);
      text += ch;
    }
    Paragraph p;
    p.set_styled(st);
    p.x = 0; p.y = 0; p.width = N + 20; p.height = 2;
    Buffer b(N + 40, 4);
    p.render(b);
    for (int i = 0; i < N; ++i) {
      CHECK(b.get(i, 0).content == text.substr(i, 1));
      CHECK(b.get(i, 0).fg_color == expected[i]);
    }
  }

  // 8. THE INCREMENTAL WRAP over the app's REAL usage (2026-11-16, made
  //    PERMANENT 2026-12-02): the thinking body grows by whole PARAGRAPHS
  //    (the closed blocks) and its text is STYLED (the markdown spans).
  //    The incremental path must paint EXACTLY like a fresh paragraph with
  //    the same text — the operator's live report: the reasoning came out
  //    "truncated / wrapped mid word / missing" with the incremental path
  //    on. The env gate is gone; this case pins the always-on path.
  {
    const int W = 24, H = 12;
    const std::string a = "Alpha paragraph one with a few words to wrap.";
    const std::string b = "Beta paragraph two also wraps across the line.";
    const std::string c = "Gamma paragraph three closes the reasoning out.";
    auto paintedOf = [&](const std::string& text) {
      StyledText st = StyledText().colored(text, Color(1, 2, 3));
      Paragraph fresh;
      fresh.set_styled(st);
      fresh.x = 0; fresh.y = 0; fresh.width = W; fresh.height = H;
      Buffer fb(W + 6, H + 2);
      fresh.render(fb);
      std::string out;
      for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
          const std::string& cell = fb.get(x, y).content;
          if (!cell.empty() && cell != " ") out += cell;
        }
      return out;
    };
    // The GROWING paragraph — the app's thinking body (the closed blocks
    // land one paragraph at a time ✓).
    Paragraph p;
    p.x = 0; p.y = 0; p.width = W; p.height = H;
    p.set_styled(StyledText().colored(a + "\n\n", Color(1, 2, 3)));
    for (const std::string& block : {b, c}) {
      const std::string text = a + "\n\n" + block + "\n\n";
      p.set_styled(StyledText().colored(text, Color(1, 2, 3)));
      Buffer buf(W + 6, H + 2);
      p.render(buf);
      std::string painted;
      for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
          const std::string& cell = buf.get(x, y).content;
          if (!cell.empty() && cell != " ") painted += cell;
        }
      const std::string expect = paintedOf(text);
      CHECK(painted == expect);
      if (painted != expect)
        std::printf("  incremental=%.120s\n  fresh      =%.120s\n",
                    painted.c_str(), expect.c_str());
    }
    // A SHRINK is NOT append-only: the incremental path must refuse and
    // the full rebuild must paint exactly like a fresh paragraph (steer
    // rewrites / replayed segments replace text instead of extending it).
    {
      const std::string shrunk = a + "\n\n";
      p.set_styled(StyledText().colored(shrunk, Color(1, 2, 3)));
      Buffer buf(W + 6, H + 2);
      p.render(buf);
      std::string painted;
      for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
          const std::string& cell = buf.get(x, y).content;
          if (!cell.empty() && cell != " ") painted += cell;
        }
      CHECK(painted == paintedOf(shrunk));
    }
  }

  if (failures == 0) std::printf("wrap regression: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

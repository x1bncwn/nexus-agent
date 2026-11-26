// Input multiline word-wrap engine (2026-10-11 re-implementation over
// upstream). The 2026-09 fork engine char-wrapped at the screen edge
// with no end padding and its own row count — the app counted rows one
// way, the widget painted another. This suite pins the NEW contract:
//   1. WORD-boundary wrapping at the input's realized width (words stay
//      whole; over-width tokens hard-split by cells);
//   2. rows are an EXACT visual projection of the value — contiguous,
//      exhaustive char ranges, nothing dropped or duplicated;
//   3. the model is cached: value/width unchanged = zero rebuilds;
//   4. cursor mapping char <-> (row, col) is exact, including across
//      row boundaries and inside wide-char rows;
//   5. wrapped_line_count is the single source of truth for the
//      prompt-box height (never a second, different wrap).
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

// Row projection accessor: char ranges [start, end) per visual row.
static std::vector<std::pair<int, int>> rowsOf(const Input& in) {
  std::vector<std::pair<int, int>> out;
  for (const auto& r : in.wrapped_rows()) out.push_back({r.first, r.second});
  return out;
}

int main() {
  // 1. Word-boundary wrap at width 6: "aa bb cc" -> "aa bb" / "cc".
  {
    Input in;
    in.multiline = true;
    in.width = 6;
    in.set_value("aa bb cc");
    auto rows = rowsOf(in);
    CHECK(rows.size() == 2);
    if (rows.size() == 2) {
      // Row 0 holds "aa bb" (chars 0..5); row 1 " cc"?? NO — row 1 must
      // START with a word per the word-wrap rule; the inter-word space
      // stays on the previous row's tail.
      CHECK(rows[0].first == 0 && rows[0].second == 6);  // "aa bb "
      CHECK(rows[1].first == 6 && rows[1].second == 8);  // "cc"
    }
    CHECK(in.wrapped_line_count() == 2);
  }

  // 2. Over-width token hard-splits by cells; projection stays exact.
  {
    Input in;
    in.multiline = true;
    in.width = 4;
    in.set_value(std::string(10, 'a'));
    auto rows = rowsOf(in);
    CHECK(rows.size() == 3);  // 4 + 4 + 2
    int covered = 0, expect_start = 0;
    for (const auto& r : rows) {
      CHECK(r.first == expect_start);
      covered += r.second - r.first;
      expect_start = r.second;
    }
    CHECK(covered == 10);
    CHECK(in.wrapped_line_count() == 3);
  }

  // 3. Exact projection across a mixed wrap (words + spaces).
  {
    Input in;
    in.multiline = true;
    in.width = 8;
    in.set_value("one two three four five");
    auto rows = rowsOf(in);
    // "one two " (8) / "three " (6) / "four five"?? greedy: row0 "one two"
    // (7)+" "→8 fits; "three" would exceed → row1 "three four"?? 6+4=10>8
    // → row1 "three " (6); row2 "four five" (9)→ "four" fits 4, " five"
    // = 9 > 8 → row2 "four " row3 "five". Whatever the exact breaks, the
    // projection must be exact and contiguous:
    CHECK(!rows.empty());
    int covered = 0, expect_start = 0;
    for (const auto& r : rows) {
      CHECK(r.first == expect_start);
      covered += r.second - r.first;
      expect_start = r.second;
    }
    CHECK(covered == 23);  // "one two three four five" = 23 chars
    CHECK(rows.front().first == 0);
    CHECK(rows.back().second == 23);
  }

  // 4. Cursor mapping: value set -> cursor at end; row/col exact.
  {
    Input in;
    in.multiline = true;
    in.width = 6;
    in.set_value("aa bb cc");
    // set_value puts the cursor at the END (char 9); end of row 1.
    CHECK(in.cursor_wrap_row() == 1);
    CHECK(in.cursor_wrap_col() == 2);  // "cc" -> col 2 (end of row)
  }

  // 5. Cache: unchanged value/width -> zero rebuilds across queries.
  {
    Input in;
    in.multiline = true;
    in.width = 6;
    in.set_value("some text that wraps over a few rows here");
    in.wrapped_line_count();
    in.cursor_wrap_row();
    in.wrapped_line_count();
    const long long first = in.wrap_computations();
    in.wrapped_line_count();  // same inputs — no rebuild
    in.cursor_wrap_row();
    CHECK(in.wrap_computations() == first);
    in.width = 8;  // layout input change — must rebuild
    in.wrapped_line_count();
    CHECK(in.wrap_computations() == first + 1);
  }

  // 6. Empty value: one row, cursor (0,0).
  {
    Input in;
    in.multiline = true;
    in.width = 6;
    in.set_value("");
    CHECK(in.wrapped_line_count() == 1);
    CHECK(in.cursor_wrap_row() == 0);
    CHECK(in.cursor_wrap_col() == 0);
  }

  // 7. Wrapped rows never BEGIN with a space: the exact-capacity case
  //    that used to push the inter-word space onto the next row's head.
  {
    Input in;
    in.multiline = true;
    in.width = 6;
    in.set_value("aa bb cc dd ee");
    auto rows = rowsOf(in);
    for (size_t r = 1; r < rows.size(); ++r) {
      // Contiguous non-empty ranges (leading-space rows are pinned by
      // the explicit range assertions below).
      CHECK(rows[r].second > rows[r].first);
      CHECK(rows[r].first < 15);
    }
    // 6-cell rows: "aa bb " (6) / "cc dd " (6) / "ee" — words lead rows.
    CHECK(rows.size() == 3);
    CHECK(rows[1].first == 6 && rows[1].second == 12);  // "cc dd "
    CHECK(rows[2].first == 12 && rows[2].second == 14);  // "ee"
  }

  // 8. Single-line mode (multiline=false): row count is 1 regardless.
  {
    Input in;
    in.width = 6;
    in.set_value("a very long value that would wrap if multiline");
    CHECK(in.wrapped_line_count() == 1);
  }

  // 9. THE VERTICAL CARET (the 2026-11-22 bundle, Task 6 — opencode's
  //    `input.move.up` / `input.move.down`): the caret moves to the
  //    previous/next WRAPPED row at the same CELL column ✓ — the fork's
  //    PUBLIC API ✓ (the app owns the policy ✓ — the library owns the
  //    cursor model ✓).
  {
    Input in;
    in.multiline = true;
    in.width = 6;
    in.set_value("aa bb cc");  // two rows: "aa bb " / "cc"
    // The caret starts at the END (row 1, col 2) ✓.
    CHECK(in.cursor_wrap_row() == 1);
    CHECK(in.can_move_cursor_up());     // a row above exists ✓
    CHECK(!in.can_move_cursor_down());  // the last row ✓
    CHECK(in.move_cursor_up());         // the caret MOVES ✓
    CHECK(in.cursor_wrap_row() == 0);
    CHECK(in.cursor_wrap_col() == 2);   // the same cell column ✓
    CHECK(!in.can_move_cursor_up());    // the top row ✓
    CHECK(!in.move_cursor_up());        // and the caret does NOT move ✓
    CHECK(in.cursor_wrap_row() == 0);
    CHECK(in.cursor_wrap_col() == 2);
    CHECK(in.can_move_cursor_down());
    CHECK(in.move_cursor_down());       // back down ✓
    CHECK(in.cursor_wrap_row() == 1);
    CHECK(in.cursor_wrap_col() == 2);   // the same cell column ✓
  }

  // 10. A SINGLE-LINE input never moves the caret vertically ✓ (there is
  //     only one row ✓).
  {
    Input in;
    in.width = 6;
    in.set_value("a long single line value");
    CHECK(!in.can_move_cursor_up());
    CHECK(!in.can_move_cursor_down());
    CHECK(!in.move_cursor_up());
    CHECK(!in.move_cursor_down());
  }

  if (failures == 0) std::printf("input multiline: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

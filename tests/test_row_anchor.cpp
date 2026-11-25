// RowAnchor: the row-top anchor's geometry — where a row sits in the
// scrollable content, and how tall the content is.
//
// The arithmetic is PURE so it can be pinned without a terminal: the
// anchor walks the parts in PAINT order and counts the VISIBLE ones
// (the window read's rule). Counting a HIDDEN part lands the anchor one
// row too far — the toggled row's header then sits exactly one row
// above the viewport and the operator cannot see (or click) it.
#include <cstdio>
#include <vector>

#include "tui/row_anchor.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::anchorFor;
using nexus::RowSpan;

int main() {
  // --- the target row's first content row = the visible rows above it.
  {
    std::vector<RowSpan> rows = {
        {0, true, 1},   // the ready line
        {1, true, 1},   // the prompt line
        {2, true, 1500},  // the target row (the expanded block)
    };
    const auto a = anchorFor(rows, 2);
    CHECK(a.found);
    CHECK(a.rowTop == 2);     // the two rows above it
    CHECK(a.content == 1502);  // every visible row
  }

  // --- the HIDDEN parts contribute NOTHING (the window read's rule ✓).
  {
    std::vector<RowSpan> rows = {
        {0, true, 1},
        {1, false, 1},   // hidden (the live thinking paragraph)
        {2, false, 1},   // hidden (the live reply paragraph)
        {3, true, 1500},  // the target row
    };
    const auto a = anchorFor(rows, 3);
    CHECK(a.found);
    CHECK(a.rowTop == 1);     // the hidden rows are NOT counted ✓
    CHECK(a.content == 1501);
  }

  // --- a hidden TARGET row: it contributes no rows, so the anchor is
  //     the rows above it (the row is not on screen — the offset still
  //     lands on its place ✓).
  {
    std::vector<RowSpan> rows = {
        {0, true, 4},
        {1, false, 900},
    };
    const auto a = anchorFor(rows, 1);
    CHECK(a.found);
    CHECK(a.rowTop == 4);
    CHECK(a.content == 4);
  }

  // --- an unknown target: no anchor (the caller must not scroll ✓).
  {
    std::vector<RowSpan> rows = {
        {0, true, 4},
        {1, true, 4},
    };
    const auto a = anchorFor(rows, 99);
    CHECK(!a.found);
    CHECK(a.rowTop == 8);  // every visible row counted
    CHECK(a.content == 8);
  }

  // --- an empty list: no anchor ✓.
  {
    const auto a = anchorFor({}, 0);
    CHECK(!a.found);
    CHECK(a.rowTop == 0);
    CHECK(a.content == 0);
  }

  // --- the PAINT order is the given order (the result row's anchor sits
  //     under its call row ✓ — the order the window read paints ✓).
  {
    std::vector<RowSpan> rows = {
        {0, true, 1},   // the call row
        {2, true, 3},   // the result row (anchored under the call ✓)
        {1, true, 1},   // the next call row
    };
    const auto a = anchorFor(rows, 2);
    CHECK(a.found);
    CHECK(a.rowTop == 1);  // the call row is above it ✓
    CHECK(a.content == 5);
  }

  if (failures) std::printf("row_anchor: %d failure(s)\n", failures);
  else std::printf("row_anchor: OK\n");
  return failures ? 1 : 0;
}

// MbPart — the spans-as-source part model (MessageBuffer redesign Task 1).
// The qt-irc contract adapted per the operator's divergence ruling: the
// SPANS are the immutable source (no raw retention — the model's output
// never changes); the wrapped-rows cache is the "cached" formatted buffer
// (format-if-dirty on read); appends extend the open part's spans.
//   1. wrapAt(width) formats the spans once; a clean re-wrapAt is O(0)
//      (the work counter proves it);
//   2. append extends the spans; only the appended region re-wraps
//      (bounded work per call, not a full re-format);
//   3. width change = full re-wrap of the SPANS (never a raw re-parse —
//      there is no raw);
//   4. visible() gates the layout contribution (collapse/expand).
#include <cstdio>
#include <string>

#include <nexus_tui.hpp>

#include "tui/mb_part.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using namespace nexus;

int main() {
  // 1. wrapAt formats once; clean re-wrap is zero work.
  {
    MbPart p;
    p.spans.colored("hello world this is a formatted part", nexustui::Color(1, 2, 3));
    p.wrapAt(20);
    const long long first = p.wrapWork();
    CHECK(first > 0);
    CHECK(p.rowCount() == 2);  // wraps at width 20
    CHECK(p.contentHeight() == 2);
    p.wrapAt(20);  // clean: same width, no change
    CHECK(p.wrapWork() == first);  // zero new work
  }

  // 2. THE BOUNDED WORK CONTRACT: append re-wraps only the TAIL (the
  //    last row + the appended cells); all earlier rows are kept
  //    verbatim (immutable — the content before the append cannot
  //    change). The work counter pins it: appending to a 400-cell part
  //    costs the tail, not the whole.
  {
    MbPart p;
    std::string longText;
    for (int i = 0; i < 40; ++i) longText += std::string(9, 'x') + " ";
    p.spans.colored(longText, nexustui::Color());
    p.wrapAt(40);
    const long long base = p.wrapWork();
    p.append(" more text that changes the tail", nexustui::Color());
    p.wrapAt(40);
    const long long afterAppend = p.wrapWork() - base;
    // BOUNDED: the tail re-wrap costs ~2 rows (the last row re-wrapped +
    // the new row), NOT the full 10-row part. 2 rows × 40 cols = ~80 cells.
    CHECK(afterAppend > 0);
    CHECK(afterAppend < 120);  // comfortably < the full 400-cell re-wrap
    CHECK(p.contentHeight() == 12);  // 10 rows + the tail spills to 2 more
  }

  // 3. Width change = full re-wrap of the spans.
  {
    MbPart p;
    p.spans.colored("the quick brown fox jumps over the lazy dog",
                    nexustui::Color());
    p.wrapAt(10);
    const int narrow = p.rowCount();
    p.wrapAt(40);
    CHECK(p.rowCount() < narrow);
    CHECK(p.contentHeight() == p.rowCount());
  }

  // 4. Visibility gates the layout contribution (collapse/expand).
  {
    MbPart p;
    p.spans.colored("collapse me", nexustui::Color());
    p.wrapAt(10);
    CHECK(p.visible == true);
    CHECK(p.contentHeight() > 0);
    p.visible = false;
    CHECK(p.contentHeight() == 0);
    p.visible = true;
    CHECK(p.contentHeight() > 0);
  }

  // 5. Empty part: one row, no crash.
  {
    MbPart p;
    p.wrapAt(20);
    CHECK(p.rowCount() == 0);  // upstream: empty wraps to 0 rows; contentHeight floors at 1
    CHECK(p.contentHeight() >= 1);
  }

  if (failures == 0) std::printf("mb_part: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

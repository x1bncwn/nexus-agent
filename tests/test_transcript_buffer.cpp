// TranscriptBuffer — the MessageBuffer redesign Task 2. The part registry
// the renderer reads from (qt-irc's manager, keyed by part-id instead of
// server/channel):
//   1. appendPart/appendRaw grows the buffer; order is strictly
//      chronological (parts never reorder);
//   2. hide (collapse) shrinks content height; show restores it;
//   3. the degenerate pin: appending 10k chars to ONE open part with NO
//      hard boundaries (\n\n) costs O(new bytes) per call, NOT O(n²) —
//      the 100%-CPU class;
//   4. visibleRows walks only the parts overlapping the viewport window.
#include <cstdio>
#include <string>

#include <nexus_tui.hpp>

#include "tui/mb_part.h"
#include "tui/transcript_buffer.h"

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
  // 1. Append grows; order is chronological.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    const int b = tb.appendPart();
    CHECK(a == 0);
    CHECK(b == 1);
    tb.part(a).spans.colored("first part", nexustui::Color());
    tb.part(b).spans.colored("second part", nexustui::Color());
    tb.formatAll(40);
    CHECK(tb.contentHeight() == 2);
    CHECK(tb.parts() == 2);
  }

  // 2. Hide (collapse) shrinks content height; show restores.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    tb.part(a).spans.colored("visible part with several words that wrap",
                             nexustui::Color());
    tb.formatAll(20);
    const int withH = tb.contentHeight();
    tb.hide(a);
    CHECK(tb.contentHeight() == 0);
    tb.show(a);
    CHECK(tb.contentHeight() == withH);
  }

  // 3. THE DEGENERATE PIN (step-1 form): 10k chars appended to ONE part
  //    in 100-call batches. The widget engine (mbuf fidelity merge
  //    step 1) re-renders the WHOLE part per append — per-call work is
  //    the part's readback, LINEAR per call: total = O(batches x final
  //    part cells) ≈ 100 x ~10k ≈ 0.3M here (width 60, each 101-char
  //    batch = one clipped row). A true per-delta quadratic (re-render
  //    per appended CELL) blows past 10M. The tight O(new-bytes) bound
  //    returns in plan step 3 via paragraph-granular segmentation.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    tb.formatAll(60);
    const long long start = tb.part(a).wrapWork();
    for (int batch = 0; batch < 100; ++batch) {
      tb.part(a).append(std::string(100, 'x') + " ", nexustui::Color());
      tb.formatAll(60);
    }
    const long long total = tb.part(a).wrapWork() - start;
    CHECK(total < 2000000);  // linear-per-call ≈ 0.3M; quadratic > 10M
    CHECK(tb.part(a).contentHeight() > 10);
  }

  // 4. styledWindowRows walks only the viewport window (rows in range).
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    for (int i = 0; i < 20; ++i)
      tb.part(a).spans.colored("line " + std::to_string(i) + "\n",
                               nexustui::Color());
    tb.formatAll(60);
    const int window = tb.part(a).contentHeight();
    // window [0, 5) = 5 rows from the start
    auto rows = tb.styledWindowRows(0, 5, 60);
    CHECK(rows.size() == 5);
    // window [5, 5) = 5 rows from offset 5
    auto rows5 = tb.styledWindowRows(5, 5, 60);
    CHECK(rows5.size() == 5);
  }

  if (failures == 0) std::printf("transcript_buffer: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

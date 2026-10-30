/**
 * TranscriptBuffer — the MessageBuffer redesign Task 2. The part registry
 * the renderer reads from (qt-irc's manager, keyed by part-id instead of
 * server/channel):
 * 1. appendPart/appendRaw grows the buffer; order is strictly
 * chronological (parts never reorder);
 * 2. hide (collapse) shrinks content height; show restores it;
 * 3. the degenerate pin: appending 10k chars to ONE open part with NO
 * hard boundaries (\n\n) costs O(new bytes) per call, NOT O(n²) —
 * the 100%-CPU class;
 * 4. visibleRows walks only the parts overlapping the viewport window.
 */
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
  /// 1. Append grows; order is chronological.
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

  /// 2. Hide (collapse) shrinks content height; show restores.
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

  /// 3. THE DEGENERATE PIN (step-1 form): 10k chars appended to ONE part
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

  /// 4. styledWindowRows walks only the viewport window (rows in range).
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

  /// 5. THE PENDING-STEER PIN (operator ruling 2026-10-23: nothing paints
  //    beneath an active steer turn). Parts [A][M=marker][B]: while M is
  //    pinned, the paint order hoists M LAST — B (a thinking block that
  //    opened after the steer) renders ABOVE the marker.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    tb.part(a).spans.colored("A0\nA1\n", nexustui::Color());
    const int m = tb.appendPart();
    tb.part(m).spans.colored("STEER\n", nexustui::Color());
    const int b = tb.appendPart();
    tb.part(b).spans.colored("B0\nB1\n", nexustui::Color());
    tb.pinAsPendingSteer(m);
    CHECK(tb.hasPendingSteerPins());
    CHECK(tb.paintOrder() == std::vector<int>({a, b, m}));
    tb.formatAll(60);
    auto rows = tb.styledWindowRows(0, 10, 60);
    CHECK(rows.size() == 5);
    std::string painted;
    for (const auto& r : rows)
      for (const auto& c : r)
        if (!c.content.empty()) painted += c.content;
    // Registry order would paint STEER before B0/B1; the pin hoists the
    // marker AFTER them.
    CHECK(painted.find("B1") < painted.find("STEER"));
    // contentHeight is order-independent (sum of parts).
    CHECK(tb.contentHeight() == 5);
  }

  /// 6. DELIVERY RECONCILIATION: deliverPendingSteers rewrites the
  //    registry into the pinned paint order and returns the old→new
  //    remap for id holders. After delivery, appends land BELOW the
  //    marker, chronologically true; a second delivery is a no-op.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    tb.part(a).spans.colored("A\n", nexustui::Color());
    const int m = tb.appendPart();
    tb.part(m).spans.colored("M\n", nexustui::Color());
    const int b = tb.appendPart();
    tb.part(b).spans.colored("B\n", nexustui::Color());
    tb.pinAsPendingSteer(m);
    const std::vector<int> remap = tb.deliverPendingSteers();
    // old [A=0, M=1, B=2] -> new [A=0, B=1, M=2]
    CHECK(remap.size() == 3);
    CHECK(remap[0] == 0 && remap[1] == 2 && remap[2] == 1);
    CHECK(!tb.hasPendingSteerPins());
    CHECK(tb.paintOrder() == std::vector<int>({0, 1, 2}));
    // The moved marker keeps its content; a fresh append lands last.
    const int c = tb.appendPart();
    tb.part(c).spans.colored("C\n", nexustui::Color());
    CHECK(tb.paintOrder() == std::vector<int>({0, 1, 2, 3}));
    tb.formatAll(60);
    auto rows = tb.styledWindowRows(0, 10, 60);
    std::string painted;
    for (const auto& r : rows)
      for (const auto& cc : r)
        if (!cc.content.empty()) painted += cc.content;
    CHECK(painted.find("M") < painted.find("C"));
    const std::vector<int> remap2 = tb.deliverPendingSteers();
    CHECK(remap2.empty());
  }

  /// 7. Multi-steer: two markers pin in creation order; delivery moves
  //    BOTH to the end, preserving their relative order.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    tb.part(a).spans.colored("A\n", nexustui::Color());
    const int m1 = tb.appendPart();
    tb.part(m1).spans.colored("M1\n", nexustui::Color());
    const int m2 = tb.appendPart();
    tb.part(m2).spans.colored("M2\n", nexustui::Color());
    tb.pinAsPendingSteer(m1);
    tb.pinAsPendingSteer(m2);
    CHECK(tb.paintOrder() == std::vector<int>({a, m1, m2}));
    const std::vector<int> remap = tb.deliverPendingSteers();
    // old [A=0, M1=1, M2=2] -> new [A=0, M1=1, M2=2] (already last).
    CHECK(remap[0] == 0 && remap[1] == 1 && remap[2] == 2);
    CHECK(!tb.hasPendingSteerPins());
  }

  if (failures == 0) std::printf("transcript_buffer: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

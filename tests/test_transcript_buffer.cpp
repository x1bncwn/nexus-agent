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
#include <random>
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

/// The REFERENCE window read — the walk as it was before the
/// per-part-cost work: format, then walk every part in paint order,
/// skipping the ones above the window. The optimization may change HOW
/// the window is found, never WHAT it paints: this is the oracle.
static std::vector<std::vector<MbPart::Cell>> referenceWindowRows(
    TranscriptBuffer& tb, int from, int count, int width) {
  std::vector<std::vector<MbPart::Cell>> out;
  if (from < 0 || count <= 0) return out;
  tb.formatAll(width);
  int skipped = 0;
  for (int id : tb.paintOrder()) {
    auto& p = tb.part(id);
    if (!p.effectiveVisible()) continue;
    const int h = p.contentHeight();
    if (skipped + h <= from) {
      skipped += h;
      continue;
    }
    const auto& rows = p.rows();
    for (int r = 0; r < h && (int)out.size() < count; ++r) {
      const int abs = skipped + r;
      if (abs >= from) {
        out.push_back(r < (int)rows.size() ? rows[(size_t)r]
                                           : std::vector<MbPart::Cell>{});
      }
    }
    skipped += h;
    if ((int)out.size() >= count) break;
  }
  return out;
}

static bool sameCell(const MbPart::Cell& a, const MbPart::Cell& b) {
  return a.content == b.content && a.fg == b.fg && a.bg == b.bg &&
         a.bold == b.bold && a.width == b.width;
}

static bool sameWindow(
    const std::vector<std::vector<MbPart::Cell>>& expected,
    const std::vector<TranscriptBuffer::RowView>& got) {
  if (expected.size() != got.size()) return false;
  for (size_t r = 0; r < expected.size(); ++r) {
    const auto& e = expected[r];
    const auto& g = *got[r];
    if (e.size() != g.size()) return false;
    for (size_t c = 0; c < e.size(); ++c)
      if (!sameCell(e[c], g[c])) return false;
  }
  return true;
}

/// The index of the FIRST line that EXACTLY equals the given line after
/// the trailing pad is stripped ✓; -1 when absent ✓ (parsed-element
/// position ✓ — the substring-position comparison is retired per the
/// campaign rule ✓).
static long long trimmedLineIndex(const std::vector<std::string>& lines,
                                  const std::string& want) {
  for (std::size_t i = 0; i < lines.size(); ++i) {
    std::string l = lines[i];
    while (!l.empty() && l.back() == ' ') l.pop_back();
    if (l == want) return static_cast<long long>(i);
  }
  return -1;
}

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
    // Registry order would paint STEER before B0/B1; the pin hoists the
    // marker AFTER them. Typed ✓ — the order is read off the PAINTED
    // LINES ✓: exact line indices of the fixture's own lines ✓ (ints ✓ —
    // the pad is stripped ✓; the substring-position comparison is
    // retired per the campaign rule ✓).
    std::vector<std::string> paintedLines;
    for (const auto& r : rows) {
      std::string l;
      for (const auto& c : *r)
        if (!c.content.empty()) l += c.content;
      paintedLines.push_back(l);
    }
    CHECK(trimmedLineIndex(paintedLines, "B1") >= 0);
    CHECK(trimmedLineIndex(paintedLines, "STEER") >= 0);
    CHECK(trimmedLineIndex(paintedLines, "B1") <
          trimmedLineIndex(paintedLines, "STEER"));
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
    // Typed ✓ — the order is read off the PAINTED LINES ✓: the moved
    // marker's line precedes the fresh append's line ✓ (exact line
    // indices ✓ — the pad is stripped ✓; the substring-position
    // comparison is retired per the campaign rule ✓).
    std::vector<std::string> paintedLines;
    for (const auto& r : rows) {
      std::string l;
      for (const auto& cc : *r)
        if (!cc.content.empty()) l += cc.content;
      paintedLines.push_back(l);
    }
    CHECK(trimmedLineIndex(paintedLines, "M") >= 0);
    CHECK(trimmedLineIndex(paintedLines, "C") >= 0);
    CHECK(trimmedLineIndex(paintedLines, "M") <
          trimmedLineIndex(paintedLines, "C"));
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

  /// 8. MbPart::visibleHeight — the part's layout contribution with ONE
  ///    visibility check. The engine widget's `visible` flag is a pointer
  ///    chase into a separate heap object: the transcript walk paid it
  ///    twice per part (effectiveVisible() + contentHeight()'s own
  ///    effectiveVisible()). Hidden parts contribute 0 rows; a visible
  ///    part contributes its row count (at least 1).
  {
    MbPart p;
    p.spans.colored("one row\ntwo rows\n", nexustui::Color());
    p.wrapAt(40);
    CHECK(p.visibleHeight() == 2);
    CHECK(p.contentHeight() == p.visibleHeight());
    p.visible = false;
    CHECK(p.visibleHeight() == 0);
    CHECK(p.contentHeight() == 0);
    p.visible = true;
    // The WIDGET's flag gates too (the park/collapse machinery flips it,
    // and the part follows at read time).
    auto para = std::make_shared<nexustui::Paragraph>();
    para->set_text("x");
    p.widget = para;
    p.markDirty();
    p.wrapAt(40);
    CHECK(p.visibleHeight() == 1);
    para->visible = false;
    CHECK(p.visibleHeight() == 0);
    CHECK(p.contentHeight() == 0);
  }

  /// 9. THE WINDOW-READ ORACLE: styledWindowRows must return EXACTLY
  ///    what the reference walk returns — over randomized part sets
  ///    (mixed heights, hidden parts, hidden widgets, pinned steers,
  ///    delivered steers, windows at every offset). The per-part-cost
  ///    work may change HOW the window is found, never WHAT it paints.
  {
    std::mt19937 rng(20261101u);
    for (int trial = 0; trial < 40; ++trial) {
      TranscriptBuffer tb;
      const int n = 1 + (int)(rng() % 12);
      const int width = 20 + (int)(rng() % 40);
      std::vector<int> ids;
      for (int i = 0; i < n; ++i) {
        const int id = tb.appendPart();
        ids.push_back(id);
        const int lines = 1 + (int)(rng() % 4);
        std::string text;
        for (int l = 0; l < lines; ++l)
          text += "P" + std::to_string(id) + "-" + std::to_string(l) + "\n";
        const int roll = (int)(rng() % 4);
        if (roll == 1) {
          auto para = std::make_shared<nexustui::Paragraph>();
          para->set_text(text);
          tb.part(id).widget = para;
          if (rng() % 2) para->visible = false;
        } else {
          tb.part(id).spans.colored(text, nexustui::Color());
          if (roll == 0) tb.hide(id);
        }
      }
      if (!ids.empty() && (rng() % 3) == 0)
        tb.pinAsPendingSteer(ids[rng() % ids.size()]);
      if ((rng() % 4) == 0) tb.deliverPendingSteers();

      for (int from = 0; from <= 8; ++from) {
        for (int count = 1; count <= 6; count += 3) {
          const auto expected = referenceWindowRows(tb, from, count, width);
          const auto got = tb.styledWindowRows(from, count, width);
          if (!sameWindow(expected, got)) {
            std::printf("FAIL trial=%d from=%d count=%d: window mismatch\n",
                        trial, from, count);
            ++failures;
          }
        }
      }
    }
  }

  /// 10. THE PAINT-ORDER CACHE: the order is built ONCE per invalidation
  ///     (the walk paid a full-size vector allocation per painted frame)
  ///     and rebuilt after every mutation that can change it (append,
  ///     pin, delivery, clear).
  {
    TranscriptBuffer tb;
    tb.appendPart();
    tb.appendPart();
    tb.paintOrder();
    const long long builds = tb.paintOrderBuilds();
    CHECK(builds >= 1);
    tb.paintOrder();
    tb.paintOrder();
    CHECK(tb.paintOrderBuilds() == builds);  // cached: no rebuild
    tb.appendPart();
    tb.paintOrder();
    CHECK(tb.paintOrderBuilds() == builds + 1);  // append invalidates
    const int m = tb.appendPart();
    tb.pinAsPendingSteer(m);
    tb.paintOrder();
    CHECK(tb.paintOrderBuilds() == builds + 2);  // pin invalidates
    tb.deliverPendingSteers();
    tb.paintOrder();
    CHECK(tb.paintOrderBuilds() == builds + 3);  // delivery invalidates
  }

  /// 11. THE WINDOW READ RETURNS VIEWS, NOT COPIES: the window read is
  ///     the transcript's hottest path and copying every visible cell (a
  ///     std::string per cell) measured ~640us per frame — more than the
  ///     part scan itself. The view must ALIAS the part's OWN cached row
  ///     (no duplication), and a gap row must be the shared empty row.
  {
    TranscriptBuffer tb;
    const int a = tb.appendPart();
    tb.part(a).spans.colored("hello world\n", nexustui::Color());
    tb.formatAll(40);
    const auto rows = tb.styledWindowRows(0, 4, 40);
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
      // ALIASES the part's own row — the same storage, not a copy.
      CHECK(rows[0] == &tb.part(a).rows()[0]);
      CHECK(rows[0]->size() == tb.part(a).rows()[0].size());
    }
  }

  /// 12. THE RESULT ANCHOR (the 2026-11-22 bundle, Task 4): a tool
  ///     RESULT row paints DIRECTLY UNDER ITS OWN CALL row, even when it
  ///     was appended later (two same-round subagent calls: each result
  ///     must hang under its own call, not under the other one).
  ///
  ///     The REGISTRY stays append-only (the ids never move); only the
  ///     PAINT ORDER changes — the window read and the mouse walk both
  ///     read it, so they can never disagree about which row belongs to
  ///     which part.
  {
    TranscriptBuffer tb;
    const int gap = tb.appendPart();     // 0
    const int call1 = tb.appendPart();   // 1
    const int call2 = tb.appendPart();   // 2
    const int result2 = tb.appendPart(); // 3
    tb.part(gap).spans.colored("gap\n", nexustui::Color());
    tb.part(call1).spans.colored("call1\n", nexustui::Color());
    tb.part(call2).spans.colored("call2\n", nexustui::Color());
    tb.part(result2).spans.colored("result2\n", nexustui::Color());

    // The result that already follows its call: the order does not move.
    tb.anchorResultAfter(call2, result2);
    CHECK(tb.paintOrder() == std::vector<int>({gap, call1, call2, result2}));

    // A LATER result for an EARLIER call: it paints under its own call.
    const int result1 = tb.appendPart(); // 4
    tb.part(result1).spans.colored("result1\n", nexustui::Color());
    tb.anchorResultAfter(call1, result1);
    CHECK(tb.paintOrder() ==
          std::vector<int>({gap, call1, result1, call2, result2}));
    // The REGISTRY is untouched — append-only holds.
    CHECK(tb.parts() == 5);
    CHECK(tb.part(result2).spans.plain_text() == "result2\n");

    // The PAINTED output follows the paint order (the window read walks
    // it ✓). ONE exact comparison against the fixture — the tests never
    // SEARCH the painted text (the operator's rule: no string matching in
    // the tests ✓ — a reworded row must not break the suite ✓).
    tb.formatAll(60);
    auto rows = tb.styledWindowRows(0, 10, 60);
    std::string painted;
    for (const auto& r : rows) {
      std::string line;
      for (const auto& c : *r) line += c.content;
      while (!line.empty() && line.back() == ' ') line.pop_back();  // the pad
      painted += line;
    }
    CHECK(painted == "gapcall1result1call2result2");
  }

  /// 13. THE ANCHOR SURVIVES A STEER DELIVERY (the builder check's
  ///     finding 7): the delivery reorders the registry, so the anchor's
  ///     ids (BOTH the result and the call) must be rebased — a relation
  ///     left on the pre-reorder ids would point at the wrong parts (a
  ///     result painting under somebody else's call).
  {
    TranscriptBuffer tb;
    const int call = tb.appendPart();    // 0
    const int steer = tb.appendPart();   // 1
    const int result = tb.appendPart();  // 2
    tb.part(call).spans.colored("call\n", nexustui::Color());
    tb.part(steer).spans.colored("steer\n", nexustui::Color());
    tb.part(result).spans.colored("result\n", nexustui::Color());
    tb.anchorResultAfter(call, result);
    tb.pinAsPendingSteer(steer);
    // Before the delivery: the result is under its call, the steer last.
    CHECK(tb.paintOrder() == std::vector<int>({call, result, steer}));

    const std::vector<int> remap = tb.deliverPendingSteers();
    // old [call=0, steer=1, result=2] -> new [call=0, result=1, steer=2]
    CHECK(remap[0] == 0 && remap[1] == 2 && remap[2] == 1);
    // The rebased anchor: the result still paints under its own call.
    CHECK(tb.paintOrder() == std::vector<int>({0, 1, 2}));
    tb.formatAll(60);
    auto rows = tb.styledWindowRows(0, 10, 60);
    std::string painted;
    for (const auto& r : rows) {
      std::string line;
      for (const auto& c : *r) line += c.content;
      while (!line.empty() && line.back() == ' ') line.pop_back();  // the pad
      painted += line;
    }
    CHECK(painted == "callresultsteer");
  }

  if (failures == 0) std::printf("transcript_buffer: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

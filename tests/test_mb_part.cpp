/**
 * MbPart — the widget-engine part model (MessageBuffer fidelity merge
 * step 1, plans/2026-10-15-mbuf-fidelity-merge.md). THE WIDGET IS THE
 * WRAPPER — no parallel wrap implementation survives. Pins:
 * 1. FIDELITY BY CONSTRUCTION: a part's rows() read back EXACTLY what
 * rendering its Paragraph directly into a Buffer at the same width
 * produces (content/fg/bg/bold, cell for cell) — plain text,
 * multi-span colors, '\n' hard breaks, an over-wide token (upstream
 * CLIPS at width, never hard-splits), a CJK wide char (its skip
 * cell reads back verbatim), and the nullptr-widget fallback (the
 * lazily-created internal Paragraph — the SAME engine);
 * 2. clean wrapAt = ZERO work (the wrapWork counter AND the widget's
 * own wrap_computations_ — the content_version_ cache contract);
 * 3. append marks dirty; the re-render's rows reflect the appended
 * text and wrapWork grows by the re-render cost. STEP 1: a dirty
 * re-render re-wraps the widget's WHOLE text — the bounded
 * per-delta contract (re-render cost < the full-part first-wrap
 * cost) is deliberately NOT pinned here; it returns in plan step 3
 * via paragraph-granular segmentation;
 * 4. compound rows: an [A|B] Horizontal renders through the part with
 * both columns present in row 0 readback;
 * 5. visible=false → contentHeight()==0, wrapAt still allowed;
 * 6. the gap row: an empty part wraps to ONE blank row.
 */
#include <algorithm>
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

/// Reference: render `p` into a fresh Buffer exactly as the part's
/// engine does (content fed via set_styled, geometry at origin,
/// fitParagraph-style measure, render).
static nexustui::Buffer renderReference(nexustui::Paragraph& p, int width) {
  p.x = 0;
  p.y = 0;
  p.width = width;
  const auto lines = nexustui::Paragraph::wrap_text_static(
      p.text, width, p.first_line_indent, p.hanging_indent,
      p.preserve_whitespace);
  p.height = std::max(1, (int)lines.size());
  nexustui::Buffer buf(width, p.height);
  p.render(buf);
  return buf;
}

/// Cell-for-cell: part rows == reference buffer rows (content, fg, bg,
/// bold; every part cell width==1 — one buffer cell each).
static bool rowsMatchBuffer(const std::vector<std::vector<MbPart::Cell>>& rows,
                            const nexustui::Buffer& buf) {
  if ((int)rows.size() != buf.height()) return false;
  for (int r = 0; r < buf.height(); ++r) {
    if ((int)rows[(size_t)r].size() != buf.width()) return false;
    for (int c = 0; c < buf.width(); ++c) {
      const MbPart::Cell& pc = rows[(size_t)r][(size_t)c];
      const nexustui::Cell& bc = buf.get(c, r);
      if (pc.content != bc.content || !(pc.fg == bc.fg_color) ||
          !(pc.bg == bc.bg_color) || pc.bold != bc.bold || pc.width != 1)
        return false;
    }
  }
  return true;
}

/// One fidelity case: the same content on a direct Paragraph (rendered
/// into a reference Buffer) and on a part whose widget is a Paragraph
/// CONSTRUCTED with the content (the appendPara convention — the widget
/// is the source of truth, never re-fed from `spans`).
static void fidelityCase(const char* label, const nexustui::StyledText& st,
                         int width) {
  nexustui::Paragraph ref;
  ref.set_styled(st);
  const nexustui::Buffer buf = renderReference(ref, width);

  MbPart p;
  p.widget = std::make_shared<nexustui::Paragraph>(st);
  p.wrapAt(width);
  if (!rowsMatchBuffer(p.rows(), buf)) {
    std::printf("FAIL fidelity case \"%s\" at width %d\n", label, width);
    ++failures;
  }
}

int main() {
  /// 1. FIDELITY BY CONSTRUCTION — the golden pin: rows() == a direct
  //    Paragraph render into a Buffer at the same width.
  fidelityCase("plain", nexustui::StyledText(
                             "hello world this is a plain body that wraps"),
               20);
  {
    nexustui::StyledText st;
    st.colored("alpha ", nexustui::Color(255, 0, 0));
    st.colored("beta gamma", nexustui::Color(0, 0, 255));
    fidelityCase("multi-span", st, 12);
  }
  fidelityCase("hard breaks", nexustui::StyledText(
                                  "line one\nline two continues here"),
               12);
  {
    const nexustui::StyledText st(std::string(70, 'x'));
    fidelityCase("over-wide token", st, 40);  // upstream clips, no split
    MbPart p;
    p.widget = std::make_shared<nexustui::Paragraph>(st);
    p.wrapAt(40);
    CHECK(p.rowCount() == 1);          // one clipped line, not a hard split
    CHECK((int)p.rows()[0].size() == 40);
    bool allX = true;
    for (const auto& cell : p.rows()[0])
      if (cell.content != "x") allX = false;
    CHECK(allX);
  }
  {
    const nexustui::StyledText st("你好 world");
    fidelityCase("wide char", st, 20);
    // Skip cells read back VERBATIM (content "") and paint 1:1.
    MbPart p;
    p.widget = std::make_shared<nexustui::Paragraph>(st);
    p.wrapAt(20);
    CHECK(p.rowCount() == 1);
    const auto& r0 = p.rows()[0];
    CHECK(r0[0].content == "你");
    CHECK(r0[1].content == "");  // the wide-char skip cell
    CHECK(r0[1].width == 1);
    CHECK(r0[2].content == "好");
    CHECK(r0[3].content == "");
    CHECK(r0[4].content == " ");
    CHECK(r0[5].content == "w");
  }
  {
    // The FALLBACK (widget == nullptr) is the SAME engine: an internal
    // Paragraph with preserve_whitespace=true (the app's code-fence
    // setting) renders the spans identically.
    nexustui::Paragraph ref;
    ref.set_styled(nexustui::StyledText("fallback engine body text"));
    ref.preserve_whitespace = true;
    const nexustui::Buffer buf = renderReference(ref, 16);
    MbPart p;  // widget stays null
    p.spans.colored("fallback engine body text", nexustui::Color());
    p.wrapAt(16);
    if (!rowsMatchBuffer(p.rows(), buf)) {
      std::printf("FAIL fidelity case \"fallback\" at width 16\n");
      ++failures;
    }
  }

  /// 2. Clean-read pin: wrapAt twice with no append → the second call
  //    is zero work (the counter AND the widget's own wrap cache).
  {
    MbPart p;
    p.spans.colored("the clean read pin wraps at twenty cells",
                    nexustui::Color());
    p.wrapAt(20);
    const long long first = p.wrapWork();
    CHECK(first > 0);
    p.wrapAt(20);  // clean: same width, no change
    CHECK(p.wrapWork() == first);  // zero new work
  }
  {
    MbPart q;
    auto w = std::make_shared<nexustui::Paragraph>(
        nexustui::StyledText("widget engine clean read pin text"));
    q.widget = w;
    q.wrapAt(20);
    const long long wraps = (long long)w->wrap_computations_;
    CHECK(wraps >= 1);
    q.wrapAt(20);  // clean — the widget must NOT re-wrap
    CHECK((long long)w->wrap_computations_ == wraps);
  }

  /// 2b. THE CLOBBER PIN (live 2026-10-16 report: the thinking header,
  // tail, closed and parked parts rendered EMPTY on the buffer path):
  // a caller-owned widget updated via set_styled + markDirty must
  // re-render the WIDGET's current text — wrapAt must never re-feed the
  // creation-time `spans` over live content.
  {
    const nexustui::StyledText stale(
        "creation-time spans that must never re-appear");
    const nexustui::StyledText live("\xe2\x88\xb4 Thinking \xc2\xb7 41 tok");
    auto w = std::make_shared<nexustui::Paragraph>(stale);
    MbPart p;
    p.widget = w;
    p.spans = stale;
    p.wrapAt(30);
    w->set_styled(live);  // the caller's per-change feed
    p.markDirty();
    p.wrapAt(30);
    // Typed ✓ — the readback is EXACT ✓: row 0 IS the LIVE fixture's own
    // text ✓ (the clobber bug would paint the STALE text — the exact
    // equality against the fixture's literal is the discriminator ✓; the
    // stale absence is subsumed ✓ — a stale row 0 would be different
    // text ✓). The row COUNT is not pinned ✓ (the widget may reserve the
    // stale height ✓ — the original scan was row-count-agnostic ✓).
    std::string row0;
    for (const auto& cell : p.rows()[0])
      if (!cell.content.empty()) row0 += cell.content;
    while (!row0.empty() && row0.back() == ' ') row0.pop_back();
    CHECK(row0 == live.plain_text());
  }

  /// 3. Append pin: append marks dirty; wrapAt re-renders; the rows
  //    reflect the appended text and wrapWork grows by the re-render
  //    cost (> 0). The magnitude is NOT pinned in step 1 — the dirty
  //    re-render re-wraps the widget's WHOLE text; the bounded
  //    per-delta contract (re-render cost < the full-part first-wrap
  //    cost) RETURNS IN PLAN STEP 3 via paragraph-granular segmentation
  //    (closed segments render once; only the open tail re-renders).
  {
    MbPart p;
    p.spans.colored("seed text with a few words", nexustui::Color());
    p.wrapAt(30);
    const long long base = p.wrapWork();
    CHECK(base > 0);
    const std::string tail = " plus the appended tail";
    p.append(tail, nexustui::Color());
    p.wrapAt(30);
    const long long grew = p.wrapWork() - base;
    CHECK(grew > 0);
    // Typed ✓ — the wrap rows reflect the appended text ✓: the fixture's
    // full text wraps to TWO rows at 30 cells ✓ and the SECOND row is
    // the fixture's own tail (its leading space stripped — computed from
    // the fixture argument ✓, exact equality after the pad strip ✓).
    CHECK(p.rowCount() == 2);
    std::string row1;
    for (const auto& cell : p.rows()[1])
      if (!cell.content.empty()) row1 += cell.content;
    while (!row1.empty() && row1.back() == ' ') row1.pop_back();
    const std::string wantTail = tail.substr(tail.find_first_not_of(' '));
    CHECK(row1 == wantTail);
  }

  /// 4. Compound row pin: an [A|B] Horizontal (the gutter-row shape:
  //    [glyph Label][body Paragraph]) renders through the part with
  //    BOTH columns present in row 0 readback; continuation rows show
  //    blank gutter cells (the old hangIndent visual, by construction).
  {
    auto g = std::make_shared<nexustui::Label>(nexustui::StyledText("● "));
    g->fg_color = nexustui::Color(200, 100, 0);
    g->fixed_width = 2;  // Label ctor pins fixed_height = 1
    auto body = std::make_shared<nexustui::Paragraph>(
        nexustui::StyledText("the body text goes here and wraps"));
    body->preserve_whitespace = true;
    auto row = std::make_shared<nexustui::Horizontal>();
    row->add(g);
    row->add(body);
    MbPart p;
    p.widget = row;
    // Shadow spans (step-2 convention) — the compound widget renders
    // its children as-is; the spans must not leak into the rows.
    p.spans.colored("● ", g->fg_color);
    p.appendSpans(nexustui::StyledText("the body text goes here and wraps"));
    p.wrapAt(24);
    CHECK(p.rowCount() == 2);  // body wraps to 2 rows at width 24-2
    const auto& r0 = p.rows()[0];
    CHECK(r0[0].content == "●");  // gutter column present in row 0
    CHECK(r0[2].content == "t");  // body column present in row 0
    CHECK(r0[0].fg == g->fg_color.resolve(
                          nexustui::Theme::current().foreground));
    const auto& r1 = p.rows()[1];
    CHECK(r1[0].content == " ");  // blank gutter on the continuation row
    CHECK(r1[2].content == "h");  // "here and wraps"
  }

  /// 5. visible=false → contentHeight()==0 and wrapAt still allowed.
  {
    MbPart p;
    p.spans.colored("hidden part body", nexustui::Color());
    p.wrapAt(20);
    CHECK(p.contentHeight() > 0);
    p.visible = false;
    CHECK(p.contentHeight() == 0);
    p.wrapAt(20);  // allowed (the cache renders regardless)
    CHECK(p.rowCount() > 0);
    p.visible = true;
    CHECK(p.contentHeight() > 0);
  }

  /// 6. The gap row: an empty part wraps to ONE blank row (the old
  //    engine left 0 rows + a contentHeight floor of 1; the widget
  //    engine materializes the blank row itself).
  {
    MbPart p;
    p.wrapAt(20);
    CHECK(p.rowCount() == 1);
    CHECK(p.contentHeight() == 1);
    CHECK((int)p.rows()[0].size() == 20);
    bool allBlank = true;
    for (const auto& cell : p.rows()[0])
      if (cell.content != " ") allBlank = false;
    CHECK(allBlank);
  }

  /// 7. STALE-FIT CLIP PIN (live 2026-10-23: replay gaps): rows created
  //    before the first layout are fitted at fitParagraph's fantasy-
  //    width fallback (100) — long lines that FIT 100 measure fewer
  //    rows than the real paint width needs. The part render must
  //    derive its paint bound from CONTENT AT THE RENDER WIDTH (the
  //    measure), never from the stale fixed_height: Paragraph::render
  //    paints at most its assigned height, so a stale SHORTER fit clips
  //    the body (first rows painted, the rest of the reserved height
  //    BLANK) — the replay "many gaps" report. The part syncs the
  //    measured height back into the Paragraph so the compound layout
  //    and the render agree at ANY width.
  {
    auto g = std::make_shared<nexustui::Label>(nexustui::StyledText("  \xe2\x86\xb3  "));
    g->fixed_width = 5;  // Label ctor pins fixed_height = 1
    auto body = std::make_shared<nexustui::Paragraph>(nexustui::StyledText(
        "src/main.cpp:78:   // DO NOT touchSession here (2026-10-20): the"
        " auto-created session has\n"
        "src/main.cpp:84:   // ctx_->touchSession(sessionId_);  // REMOVED"
        " \xe2\x80\x94 see above\n"
        "\xe2\x80\xa6 +14 more lines (click to expand)"));
    body->preserve_whitespace = true;
    // The boot-time fit: fitParagraph measured the body at the width-100
    // fallback — NO wraps → fixed_height 3; addGutterRow mirrors it onto
    // the row (the exact replay-boot state).
    const auto hundred = nexustui::Paragraph::wrap_text_static(
        body->text, 100, body->first_line_indent, body->hanging_indent,
        body->preserve_whitespace);
    CHECK((int)hundred.size() == 3);
    body->fixed_height = std::max(1, (int)hundred.size());
    auto row = std::make_shared<nexustui::Horizontal>();
    row->add(g);
    row->add(body);
    row->fixed_height = body->fixed_height;
    MbPart p;
    p.widget = row;
    // The real paint: 61-col terminal → transcript width 57.
    p.wrapAt(57);
    // Expected at 57: gutter 5 → body width 52 → line1 wraps to 2 rows,
    // line2 to 3 rows, trailer 1 row (probe-verified).
    const auto expected = nexustui::Paragraph::wrap_text_static(
        body->text, 52, body->first_line_indent, body->hanging_indent,
        body->preserve_whitespace);
    CHECK((int)expected.size() == 6);
    CHECK(p.rowCount() == (int)expected.size());
    // NO fully-blank row in the part (a clip paints trailing rows blank).
    for (int r = 0; r < p.rowCount(); ++r) {
      bool anyContent = false;
      for (const auto& cell : p.rows()[(size_t)r])
        if (!cell.content.empty() && cell.content != " ") anyContent = true;
      CHECK(anyContent);
    }
    // The LAST painted row is the trailer — the clip dropped it. Typed
    // ✓: the row equals the fixture's OWN trailer line ✓ (the body
    // fixture's last line, computed from the widget's text ✓ — exact
    // equality after the gutter-pad strip ✓).
    std::string lastRow;
    for (const auto& cell : p.rows()[(size_t)(p.rowCount() - 1)])
      if (!cell.content.empty()) lastRow += cell.content;
    std::size_t b = 0;
    std::size_t e = lastRow.size();
    while (b < e && lastRow[b] == ' ') ++b;
    while (e > b && lastRow[e - 1] == ' ') --e;
    const std::size_t lastNl = body->text.rfind('\n');
    const std::string trailer =
        lastNl == std::string::npos ? body->text : body->text.substr(lastNl + 1);
    CHECK(lastRow.substr(b, e - b) == trailer);
  }

  /// N. appendSpans PRESERVES the bold flag (the 2026-12-26 full-rendering
  /// fix — the twin of nexus::appendSpans; the old copy took text+color and
  /// DROPPED bold, so the span-only tail path rendered every heading/strong
  /// run by color only).
  {
    MbPart p;
    nexustui::StyledText src;
    src.colored_bold("strong", nexustui::Color(1, 2, 3));
    src.add(" plain");
    p.appendSpans(src);
    CHECK(p.spans.spans().size() == 2);
    CHECK(p.spans.spans()[0].bold);
    CHECK(p.spans.spans()[0].color.r == 1);
    CHECK(!p.spans.spans()[1].bold);
  }

  if (failures == 0) std::printf("mb_part: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

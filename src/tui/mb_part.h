#ifndef NEXUS_TUI_MB_PART_H
#define NEXUS_TUI_MB_PART_H

/// \file mb_part.h
/// MessageBuffer fidelity merge, step 1 (2026-10-15) — the widget-engine
/// part model (plans/2026-10-15-mbuf-fidelity-merge.md). THE CONTRACT:
///   - A part OWNS its format engine: `widget` (a Paragraph for bodies;
///     the [gutter Label][body Paragraph] Horizontal for gutter rows).
///     THE WIDGET IS THE WRAPPER — no parallel wrap implementation
///     survives. wrapAt(width) assigns geometry, renders the widget
///     into the owned per-part Buffer, and READS BACK the cells into
///     the cached styled rows(): one part cell per buffer cell
///     {content, fg, bg, bold, width=1}. A wide glyph's skip cell
///     (content "") reads back verbatim — the paint blits 1:1, so
///     FIDELITY IS BY CONSTRUCTION.
///   - OWNERSHIP OF TRUTH: when `widget` is set, THE WIDGET IS THE
///     SOURCE (the ruling) — creators construct it with content, the
///     live-tail sites set_styled it per change, and wrapAt renders
///     whatever it currently holds (NEVER re-feeding `spans` — that
///     clobbered live updates empty). When `widget == nullptr`, `spans`
///     IS the source and feeds the fallback Paragraph per dirty wrap.
///   - Dirty tracking: construction and append mark dirty; wrapAt
///     clears. Mutations after a clean wrap go through append() /
///     appendSpans() (span-only parts) or set_styled + markDirty()
///     (caller-owned widgets).
///   - A dirty re-render re-wraps the widget's WHOLE text in step 1;
///     the bounded per-delta contract returns in step 3 via
///     paragraph-granular segmentation (closed segments render once;
///     only the open trailing segment re-renders per delta).
///   - visible gates the layout contribution (collapse/expand);
///     wrapAt itself is always allowed.
/// Single-threaded (the UI thread owns all of it).

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <nexus_tui.hpp>

namespace nexus {

class MbPart {
 public:
  /// A styled cell — everything the paint needs, read back 1:1 from the
  /// per-part render Buffer. This IS the rendered output unit: one part
  /// cell = one buffer cell (wide-char skip cells included, verbatim).
  struct Cell {
    std::string content;  ///< the UTF-8 codepoint content ("" = skip cell)
    nexustui::Color fg;   ///< the cell's foreground color
    nexustui::Color bg;   ///< the cell's background color
    bool bold = false;
    int width = 1;       ///< always 1: one part cell per buffer cell
  };

  /// The formatted source (markdown already rendered into spans; theme
  /// colors baked at creation). SOURCE OF TRUTH when the engine is a
  /// Paragraph: a dirty wrapAt feeds it to the widget via set_styled.
  /// Assign at creation or follow with append() — see the file banner.
  nexustui::StyledText spans;
  /// The format engine. Non-null: THE WIDGET IS THE WRAPPER — wrapAt
  /// renders it into the owned Buffer and reads the cells back (a
  /// Paragraph for bodies; the compound [gutter Label][body Paragraph]
  /// Horizontal for gutter rows). Null: the lazily-created internal
  /// Paragraph renders `spans` through the same path (gap rows,
  /// span-only callers). Assign before the first wrapAt. UI-thread
  /// only; owned for the part's lifetime.
  std::shared_ptr<nexustui::Widget> widget;
  /// Show/hide (collapse/expand): hidden parts contribute 0 height.
  bool visible = true;
  /// LEGACY (API compat only): the deleted flat-wrap engine's gutter
  /// row-prefix width. The widget engine never reads it — compound
  /// rows render their own gutter through their widget tree. Kept so
  /// the creator call sites keep compiling through the step-2 switch.
  int hangIndent = 0;

  /// Append rendered spans to the open part (the live tail path).
  /// Marks the part dirty — the next wrapAt re-renders.
  void append(const std::string& text, nexustui::Color color) {
    spans.colored(text, color);
    dirty_ = true;
  }
  void appendSpans(const nexustui::StyledText& st) {
    // THE FLAGS SURVIVE (the 2026-12-26 full-rendering fix — the twin of
    // nexus::appendSpans in src/tui/mini_highlight.h; both seams carry the
    // same rule, kept independent so this header stays nexus_tui-only):
    // bold propagates; the renderers emit no italic/underline today.
    for (const auto& s : st.spans()) {
      if (s.bold && !s.color.is_default) spans.colored_bold(s.text, s.color);
      else if (s.bold) spans.bold(s.text);
      else if (s.color.is_default) spans.add(s.text);
      else spans.colored(s.text, s.color);
    }
    dirty_ = true;
  }

  /// Mark dirty WITHOUT touching `spans` — for callers whose engine is a
  /// COMPOUND widget (the [gutter][body] rows): the body child carries
  /// the content (fed by the caller via set_styled); the part only needs
  /// the re-render signal. Extending `spans` there would double-store
  /// the body and grow O(n²) across deltas.
  void markDirty() { dirty_ = true; }

  /// Work counter: the buffer cells read back by renders. A clean
  /// wrapAt adds zero (the "closed/clean part = zero work" pin).
  long long wrapWork() const { return wrapWork_; }

  /// Format-if-dirty at `width`: render the engine widget into the
  /// owned Buffer (geometry at origin; containers laid out first — the
  /// paintChildOffscreen pattern), then read the cells back into the
  /// styled-rows cache. A clean call at the cached width does ZERO
  /// work beyond the early return. A dirty re-render re-wraps the
  /// widget's whole text in step 1 (segmentation restores the bounded
  /// contract in step 3).
  void wrapAt(int width) {
    if (width <= 0) return;
    if (!dirty_ && width_ == width) return;  // clean: zero work

    std::shared_ptr<nexustui::Widget> w = engineWidget();

    // SPAN-ONLY parts (widget == nullptr): `spans` is the source of
    // truth — feed the fallback Paragraph once per dirty wrap. When a
    // caller owns the widget, THE WIDGET IS THE SOURCE (the ruling):
    // creators construct it with content, live-tail sites set_styled it
    // per change. wrapAt must NEVER re-feed spans there — re-feeding
    // the creation-time (usually empty) spans clobbered every live
    // update: header/tail/closed/parked parts all rendered EMPTY on
    // the buffer path (the live "no thinking header" report,
    // 2026-10-16).
    if (!widget) {
      if (auto para = std::dynamic_pointer_cast<nexustui::Paragraph>(w))
        para->set_styled(spans);
    }

    // Geometry: the widget paints the part's full row width at origin.
    w->x = 0;
    w->y = 0;
    w->width = width;
    const int h = measureWidget(w);
    w->height = h;
    // Compound rows need their children's geometry assigned at the
    // measured height (Container::render paints children at their
    // ASSIGNED geometry, which only layout() assigns).
    if (auto cont = std::dynamic_pointer_cast<nexustui::Container>(w))
      cont->layout();

    // Render + read back: one part cell per buffer cell. A wide
    // glyph's skip cell (content "") reads back verbatim and paints
    // 1:1 — fidelity by construction.
    if (!buf_)
      buf_ = std::make_unique<nexustui::Buffer>(width, h);
    else
      buf_->resize(width, h);
    w->render(*buf_);

    wrapped_.assign((size_t)h, std::vector<Cell>());
    for (int r = 0; r < h; ++r) {
      std::vector<Cell>& row = wrapped_[(size_t)r];
      row.resize((size_t)width);
      for (int c = 0; c < width; ++c) {
        const nexustui::Cell& bc = buf_->get(c, r);
        Cell& pc = row[(size_t)c];
        pc.content = bc.content;
        pc.fg = bc.fg_color;
        pc.bg = bc.bg_color;
        pc.bold = bc.bold;
        pc.width = 1;
      }
    }
    wrapWork_ += (long long)h * (long long)width;

    width_ = width;
    dirty_ = false;
  }

  int rowCount() const { return (int)wrapped_.size(); }
  /// Effective visibility: the part flag AND the engine widget's. The
  /// park/collapse machinery flips the WIDGET's flag (a dozen sites);
  /// the part follows AT READ TIME — the same live semantics
  /// Container::render gives invisible children, with no per-site
  /// mirroring to maintain.
  bool effectiveVisible() const {
    return visible && (!widget || widget->visible);
  }
  /// The part's layout contribution with ONE visibility check: 0 when
  /// hidden, else the row count (at least 1). The engine widget's
  /// `visible` flag lives in a SEPARATE heap object — the pointer chase
  /// is the per-part cost of the transcript walk, so the walk must read
  /// it ONCE per part (contentHeight() used to pay it twice: its own
  /// effectiveVisible() after the walk's).
  int visibleHeight() const {
    if (!effectiveVisible()) return 0;
    return (int)wrapped_.size() > 0 ? (int)wrapped_.size() : 1;
  }
  /// The part's layout contribution (see visibleHeight).
  int contentHeight() const { return visibleHeight(); }
  /// The styled rows (the renderer paints from THIS — a 1:1 blit of
  /// the widget's render; one row per buffer row, one cell per column).
  const std::vector<std::vector<Cell>>& rows() const { return wrapped_; }

 private:
  std::vector<std::vector<Cell>> wrapped_;  ///< the cached styled rows
  /// The internal engine when `widget` is null (lazily created).
  std::shared_ptr<nexustui::Paragraph> fallback_;
  /// The per-part render surface (resized per wrap; owned).
  std::unique_ptr<nexustui::Buffer> buf_;
  int width_ = -1;     ///< the width the cache was rendered at
  bool dirty_ = true;  ///< content changed since the last wrapAt
  long long wrapWork_ = 0;

  /// The format engine: the caller's widget, or the lazily-created
  /// internal Paragraph for span-only parts.
  std::shared_ptr<nexustui::Widget> engineWidget() {
    if (widget) return widget;
    if (!fallback_) {
      fallback_ = std::make_shared<nexustui::Paragraph>();
      // The app's bodies embed fenced code and indented tool output;
      // the legacy engine preserved whitespace runs — the normalize
      // mode would flush-left them into soup.
      fallback_->preserve_whitespace = true;
    }
    return fallback_;
  }

  /// fitParagraph-style height measurement (the app's proven formula):
  /// a Paragraph measures its wrapped line count at its CURRENT width;
  /// a Container lays its children out and aggregates (side-by-side =
  /// max child height, stacking = sum). An explicit fixed_height above
  /// the content measure is honored (a caller-pinned taller row paints
  /// its extra rows blank); a stale SMALLER one loses to the fresh
  /// content measure (the offscreen stale-h lesson).
  ///
  /// STALE-FIT CLIP (live 2026-10-23, replay "many gaps" report): the
  /// measured height is WRITTEN BACK into the Paragraph's fixed_height.
  /// Paragraph::render paints at most its ASSIGNED height
  /// (`line_idx < height`), and the compound Container::layout that
  /// assigns it reads fixed_height — a fit from a DIFFERENT width (the
  /// boot-replay rows fitted at fitParagraph's width-100 fallback)
  /// would otherwise CLIP the paint to fewer rows than the content
  /// measures, leaving the rest of the reserved height blank. With the
  /// write-back, the render bound is derived from content AT THE RENDER
  /// WIDTH — measure and paint agree by construction at ANY width, with
  /// no dependence on when the caller last refitted.
  static int measureWidget(const std::shared_ptr<nexustui::Widget>& w) {
    if (auto p = std::dynamic_pointer_cast<nexustui::Paragraph>(w)) {
      const int pw = p->width > 0 ? p->width : 1;
      // The paragraph's own incremental count (2026-12-02): this used to
      // be a SECOND full wrap per measurement, outside the render layout
      // cache (see fitParagraph in main.cpp). line_count() shares the
      // same wrap settings and is append-incremental.
      int h = std::max(1, p->line_count(pw));
      if (p->fixed_height > h) h = p->fixed_height;
      p->fixed_height = h;  // render bound == measured content (see banner)
      return h;
    }
    if (auto c = std::dynamic_pointer_cast<nexustui::Container>(w)) {
      c->layout();  // assigns children x/y/width at the container's width
      const bool sideBySide =
          std::dynamic_pointer_cast<nexustui::Horizontal>(w) != nullptr;
      int h = 0;
      for (const auto& child : c->get_children()) {
        if (!child || !child->visible) continue;
        const int ch = measureWidget(child);
        h = sideBySide ? std::max(h, ch) : h + ch;
      }
      h = std::max(1, h);
      if (c->fixed_height > h) h = c->fixed_height;
      return h;
    }
    return std::max(1, w->fixed_height);
  }
};

}  // namespace nexus

#endif  // NEXUS_TUI_MB_PART_H

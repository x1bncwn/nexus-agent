#include <atomic>
#include <chrono>
#include <nexus_tui.hpp>
#include <json/json.h>
#include <deque>
#include <filesystem>
#include <functional>
#include <tuple>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <csignal>
#include <cstdlib>  // getenv — NEXUS_TRACE_SCROLL (Phase 0 scroll trace)
#include <map>      // mbufWidgetToPart_ (Task 3)

#include "agent.h"
#include "config.h"
#include "mcp/mcp_server.h"
#include "core/logger.hpp"
#include "tui/theme.h"
#include "tui/mini_highlight.h"
#include "tui/clickable_paragraph.h"
#include "tui/mb_part.h"
#include "tui/transcript_buffer.h"

using namespace nexustui;

// Bounded, keyboard-driven list picker. nexustui's plain Dialog never maps
// fixed_width/fixed_height onto width/height (MenuDialog does it manually in
// show()); and ScrollableVertical scrolls on arrows without moving focus.
// This dialog owns selection + scroll so Up/Down/Enter/Esc always work.
class PickerDialog : public Dialog {
 public:
  std::shared_ptr<ScrollableVertical> list;
  std::vector<std::shared_ptr<Button>> rows;
  std::vector<std::function<void()>> actions;
  std::function<void()> on_close;  // fired once when the picker closes
  int selected = 0;
  // When a picker is opened synchronously from inside the Enter-key handler
  // (e.g. /theme, /sessions), the SAME Enter keypress is still in flight and
  // will reach on_event() after open() returns. nexustui dispatches registered
  // key callbacks with consume=false, so the event falls through to the
  // freshly-opened dialog and fires actions[0] before a single frame draws.
  // This flag swallows exactly one Enter to drop that ghost activation.
  bool swallow_next_enter = false;

  explicit PickerDialog(App *app) : Dialog(app, BorderStyle::Rounded) {}

  void dismiss() {
    // close() → App::close_dialog hides us; also run the one-shot hook.
    close();
    if (on_close) {
      auto f = std::move(on_close);
      on_close = nullptr;
      f();
    }
  }

  void select(int i) {
    if (rows.empty()) return;
    selected = std::max(0, std::min(i, (int)rows.size() - 1));
    for (size_t k = 0; k < rows.size(); ++k)
      rows[k]->set_focus((int)k == selected);
    int vis = list && list->height > 0 ? list->height : 1;
    if (selected < list->scroll_offset) list->scroll_offset = selected;
    if (selected >= list->scroll_offset + vis)
      list->scroll_offset = selected - vis + 1;
    if (list->scroll_offset < 0) list->scroll_offset = 0;
    layout();  // re-position children for the new scroll offset
  }

  bool on_event(const Event &e) override {
    if (!is_open) return false;
    if (e.is_key_event()) {
      // Drop the ghost Enter that opened us synchronously (see flag docs).
      if (e.is_enter() && swallow_next_enter) {
        swallow_next_enter = false;
        return true;
      }
      if (e.is_escape()) { dismiss(); return true; }
      if (e.is_nav_up()) { select(selected - 1); return true; }
      if (e.is_nav_down()) { select(selected + 1); return true; }
      if (e.is_enter() && selected < (int)actions.size()) {
        actions[selected]();
        return true;
      }
    }
    return Dialog::on_event(e);
  }
};


namespace {

// ==== Live-stream buffers ==================================================
// Mutated from the agent worker thread (via the AgentEvent sink) on every SSE
// delta; flushed into widgets by a ~80ms timer on the UI thread. No per-delta
// redraw — the timer is the coalescer.
struct TurnFeed {
  std::mutex m;
  std::string reasoning;  // folded delta.reasoning_content (thinking), this turn
  std::string content;    // folded delta.content (envelope JSON), this turn
  bool dirty = false;
};

// Width-fitted paragraph height — Paragraph has no auto-height, and
// ScrollableVertical flex-distributes container height across unfixed
// children, so every transcript line MUST have its wrapped height pinned or
// the transcript collapses weirdly (few long flex rows / clipped text).
void fitParagraph(std::shared_ptr<Paragraph> p, int width) {
  if (!p) return;
  int w = width > 4 ? width : 100;
  // Measure with the SAME wrapping settings the renderer will use, and read
  // preserve_whitespace + the indents off the paragraph itself so height
  // stays in sync with how it's painted (hardcoded 0s here would
  // under-estimate height for indented/hanging code and clip it).
  auto lines = Paragraph::wrap_text_static(p->text, w, p->first_line_indent,
                                           p->hanging_indent,
                                           p->preserve_whitespace);
  p->fixed_height = std::max(1, (int)lines.size());
}

// Incremental, JSON-string-escape-aware extraction of the live user-facing
// reply from the accumulating envelope: {"messages":[{"message":"<HERE>" ...
// Returns "" while the prefix hasn't streamed in yet, and for tool-call-only
// envelopes ({"messages":[],...}) there is nothing to show either.
//
// Only ever emits the bytes of the FIRST message string — the envelope's
// JSON scaffolding ("}]", "],", "\"end\"" etc.) is structurally excluded by
// walking the escape state machine: the loop terminates the instant it sees
// the unescaped closing quote of the message string, before any trailing
// JSON tokens stream in.
std::string liveReplyText(const std::string& content) {
  static const std::string kPrefix = "{\"messages\":[{\"message\":\"";
  if (content.rfind(kPrefix, 0) != 0) return "";
  std::string out;
  out.reserve(content.size());
  bool esc = false;
  bool terminated = false;  // saw the unescaped closing quote of message
  for (std::size_t i = kPrefix.size(); i < content.size(); ++i) {
    char c = content[i];
    if (esc) {
      switch (c) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'u':
          // \uXXXX: copy as the ASCII char only when printable-ASCII; the
          // full text is rendered when the final envelope parses anyway.
          if (i + 4 < content.size()) {
            unsigned hv = 0;
            bool ok = true;
            for (int j = 1; j <= 4; ++j) {
              char h = content[i + j];
              hv <<= 4;
              if (h >= '0' && h <= '9') hv |= (unsigned)(h - '0');
              else if (h >= 'a' && h <= 'f') hv |= (unsigned)(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') hv |= (unsigned)(h - 'A' + 10);
              else ok = false;
            }
            if (ok) { out += (hv < 0x80 ? (char)hv : '?'); i += 4; }
          }
          break;
        default: out += c; break;  // \" \\ \/ etc.
      }
      esc = false;
    } else if (c == '\\') {
      esc = true;
    } else if (c == '"') {
      // Unescaped quote: closes the message string. Never emit anything past
      // this point, so a trailing "}]" or "]}" tail cannot leak into the
      // visible reply even on a malformed/truncated streaming chunk.
      terminated = true;
      break;
    } else {
      out += c;
    }
  }
  return terminated ? out : "";
}

StyledText dimStyled(const std::string& text) {
  return StyledText().colored(text, Theme::current().input_placeholder);
}

// Right-pinned status bar, no vendored patch: the section at `fillIdx`
// absorbs whatever width remains after the others, recomputed at every
// paint so resizes/stale pre-layout widths can't desync it. The wide
// filler naturally frames the gap with the "│" separator on both sides.
class PinnedStatusBar : public StatusBar {
 public:
  size_t fillIdx = 0;
  void render(Buffer& b) override {
    if (width > 0 && fillIdx < sections.size()) {
      auto dispW = [](const StyledText& st) {
        int w = 0;
        for (const auto& ci :
             TextHelper::prepare_text_for_render(st.plain_text()))
          w += std::max(1, ci.display_width);
        return w;
      };
      int sepW = 0;
      for (const auto& sc : TextHelper::prepare_text_for_render(separator))
        sepW += sc.display_width;
      int used = (int)(sections.size() - 1) * sepW;  // a "│" per gap
      for (size_t i = 0; i < sections.size(); ++i) {
        if (i == fillIdx) continue;
        used += sections[i].fixed_width > 0
                    ? sections[i].fixed_width
                    : dispW(sections[i].styled_content);
      }
      const int fill = width - used;
      sections[fillIdx].fixed_width = fill > 0 ? fill : 0;
    }
    StatusBar::render(b);
  }
};

// Tail-following transcript: App::post callbacks run BEFORE the relayout,
// so pinning scroll inside them used a stale content_height — the old 80ms
// timer masked this by re-pinning forever. Pinning at LAYOUT time is exact.
// ClickableParagraph (transcript tool-result click-to-expand) lives in
// tui/clickable_paragraph.h — extracted so the press/release state machine
// is unit-pinned (tests/test_clickable_paragraph.cpp).

/// Phase 0 scroll diagnostics (plans/2026-10-13-scroll-stability-design.md):
/// env-gated (NEXUS_TRACE_SCROLL) DEBUG trace at every viewport-affecting
/// site — pin moves/skips, drag clamps, follow re-derivation, tail
/// visible-flips, segment parks, steer appends, follow re-arms. Hot sites
/// (pin/drag) are CHANGE-GATED so a live stream doesn't flood the log;
/// steady-state silence is itself evidence. Zero cost when the env var is
/// unset (one cached getenv). All callers are UI-thread.
void traceScroll(const std::string& msg) {
  static const bool on = std::getenv("NEXUS_TRACE_SCROLL") != nullptr;
  if (on) Logger::log(msg, Logger::DEBUG, "scroll");
}

class TailScroll : public ScrollableVertical {
 public:
  // Follow-tail policy (the UI's followTail flag); false = user scrolled
  // away, and the pin must not fight them.
  std::function<bool()> follow = [] { return true; };
  // Called by the drag handler when the user touch-scrolls (breaks follow).
  std::function<void()> on_manual_scroll = [] {};
  /// PHASE 1: explicit-gesture re-arm (bottom-release). TailScroll calls
  /// this on a drag that ends at the bottom — the only drag-side path
  /// allowed to re-arm follow. Default no-op so the widget stays standalone.
  std::function<void()> on_rearm = [] {};
  // TOUCH DRAG-TO-SCROLL (2026-09-22): with the soft keyboard hidden the
  // terminal forwards finger-drags as mouse drag events — nothing else in
  // the app scrolls on drag (wheel keys only). A press anchors y; each
  // drag scrolls by the vertical delta (natural touch direction: finger
  // up = content up). Drag = manual scroll: breaks follow while active.
  int drag_anchor_y_ = -1;

   // ---- MESSAGEBUFFER (THE transcript path, default ON since the
   // 2026-10-15 ruling; NEXUS_MBUF=0 = transition escape to the legacy
   // widget-tree walk) ------------------------------------------------------
  // The TranscriptBuffer IS the data model: parts hold spans (the
  // immutable source) + wrapped-row caches (format-once). render() is a
  // window read + blit — NO widget-tree walk, NO per-delta re-wrap of
  // live paragraphs (appends are O(new bytes) via MbPart's bounded tail).
  // The offscreen Buffer/blit is REUSED as the paint surface. Env-gated
  // OFF by default; zero cost when disabled (one cached getenv).
  bool mbuf_on_ = false;
  nexus::TranscriptBuffer mbuf_;
  /// Map: app-level widget → mbuf part id (the creators register their
  /// parts here; in-place mutations (the live tail) update the PART, not
  /// the widget — the widget under mbuf is a placeholder that never
  /// paints).
  std::map<std::shared_ptr<Widget>, int> mbufWidgetToPart_;
  /// Enable the mbuf path. THE PATH (operator ruling 2026-10-15): default
  /// ON — the parts + widget-engine + blit IS the transcript renderer.
  /// NEXUS_MBUF=0 is the TRANSITION escape to the legacy widget-tree walk
  /// (for A/B verification during the merge); it is removed once the
  /// buffer path is verified (then this setter dies with the gate).
  void mbufEnable() {
    const char* v = std::getenv("NEXUS_MBUF");
    mbuf_on_ = !(v && std::string(v) == "0");
  }
  /// Create a part for an appended row (the creator hook). Returns the
  /// part id. The caller owns filling the part's spans.
  int mbufAppendPart(const std::shared_ptr<Widget>& w) {
    const int id = mbuf_.appendPart();
    mbufWidgetToPart_[w] = id;
    return id;
  }
  /// The part for a widget (or -1 when untracked).
  int mbufPartOf(const std::shared_ptr<Widget>& w) const {
    auto it = mbufWidgetToPart_.find(w);
    return it == mbufWidgetToPart_.end() ? -1 : it->second;
  }
  /// Mark the part owning `w` dirty — the buffer path's re-render signal,
  /// the mbuf mirror of offscreenMarkDirty. EVERY widget mutation site
  /// must fire this (or the part paints stale/empty forever): the live
  /// thinking header, the tick's spinner/token refresh, the settle
  /// merge, the final-reply overwrite, the parked-block re-render.
  /// No-op when the widget is untracked or mbuf is off.
  void mbufMarkDirty(const std::shared_ptr<Widget>& w) {
    if (!mbuf_on_) return;
    const int id = mbufPartOf(w);
    if (id >= 0) mbuf_.part(id).markDirty();
  }

  // ---- CPU PASS, PHASE 1: content-space offscreen (NEXUS_OFFSCREEN=1) ---
  // Design: plans/2026-10-13-cpu-offscreen-design.md. Each row paints ONCE
  // at a fixed content-y into `off_`; render() becomes a viewport blit of
  // [scroll_offset, scroll_offset+height). The per-frame O(N_rows) paint
  // walk (Container::render painting EVERY child) is replaced by memcpy-
  // class copies; only rows whose content or geometry changed repaint their
  // bounded offscreen region. App::render's current-vs-previous diff is
  // untouched: the blit must produce a live Buffer identical to the
  // upstream path at every offset. Env-gated OFF by default; zero cost
  // (beyond the one cached getenv) when disabled. UI-thread only.
  bool offscreen_on_ = false;
  std::unique_ptr<Buffer> off_;       // content-space canvas (grows by doubling)
  int off_alloc_ = 0;                 // allocated rows in off_
  struct OffRow {
    std::shared_ptr<Widget> w;         // the child (weak by shared_ptr; rows live for the session)
    int y = 0;                         // fixed content-y (assigned at append)
    int h = 0;                         // painted height (fixed_height post-fit)
    int dirty_y0 = -1, dirty_y1 = -1;  // pending repaint range within the row
  };
  std::vector<OffRow> offRows_;
  int offContentH_ = 0;               // sum of row heights (= content_height when in sync)
  int offWidth_ = -1;                 // width the offscreen was last painted at
  bool offDirtyAll_ = true;           // full repaint needed (resize/theme/first paint)
  /// Full offscreen repaint: clears and repaints every visible row at its
  /// content-y. Used at first paint, width change, and structural events
  /// (parks, toggles, visibility flips). O(N_rows) but RARE — not per frame.
  /// 2026-10-14 display-fix pass: (a) re-read each row's height from the
  /// widget's CURRENT fixed_height (fitPara mutates it in place; the cached
  /// r.h was stale — rows painted at their append-time height), (b) skip
  /// invisible rows (upstream layout excludes them from content_height;
  /// including them misaligned the pin target), (c) ensure canvas capacity
  /// for the recomputed total, (d) LAY OUT compound rows before painting —
  /// a Horizontal's children need x/y/width assigned or they paint stale.
  void offscreenFullRepaint() {
    if (!off_ || !offscreen_on_) return;
    int needed = 0;
    for (auto& r : offRows_) {
      if (r.w && r.w->visible)
        needed += r.w->fixed_height > 0 ? r.w->fixed_height : 1;
    }
    offscreenEnsure(needed);
    off_->resize(width > 0 ? width : 1, off_alloc_);
    offWidth_ = width;
    offContentH_ = 0;
    for (auto& r : offRows_) {
      if (!r.w || !r.w->visible) continue;
      r.h = r.w->fixed_height > 0 ? r.w->fixed_height : 1;
      r.y = offContentH_;
      r.w->x = 0;
      r.w->y = r.y;
      r.w->width = width;
      r.w->height = r.h;
      paintChildOffscreen(r);
      offContentH_ += r.h;
    }
    offDirtyAll_ = false;
  }
  /// Paint one row into the offscreen canvas. The Buffer clip gates writes;
  /// we push a clip the size of the row region so a row can never bleed
  /// into its neighbor's region. Compound rows ([gutter][body] Horizontals)
  /// get layout() first — Container::render paints children at their
  /// ASSIGNED geometry, which only layout() assigns.
  void paintChildOffscreen(OffRow& r) {
    if (!off_ || !r.w) return;
    // The offscreen is TRANSCRIPT-RELATIVE: every paint — full repaint
    // AND the dirty pump — must zero the row's widget geometry first.
    // The stock layout() assigns child->x = the transcript's x (2, the
    // convo frame); a row painted after a layout pass carried that x
    // into the offscreen and the blit added the transcript x AGAIN = a
    // uniform +N left shift on every dirty-painted row (the operator's
    // offscreen=1 indent report; repro'd at exactly +1 col).
    r.w->x = 0;
    r.w->y = r.y;
    if (auto cont = std::dynamic_pointer_cast<Container>(r.w))
      cont->layout();
    off_->push_clip({0, r.y, width > 0 ? width : 1, r.h});
    r.w->render(*off_);
    off_->pop_clip();
  }
  /// Grow the offscreen canvas (doubling) to hold at least `rows` rows.
  void offscreenEnsure(int rows) {
    if (!offscreen_on_) return;
    if (off_ && rows <= off_alloc_) return;
    int alloc = off_alloc_ > 0 ? off_alloc_ : 64;
    while (alloc < rows) alloc *= 2;
    if (!off_) off_ = std::make_unique<Buffer>(width > 0 ? width : 1, alloc);
    else off_->resize(width > 0 ? width : 1, alloc);
    off_alloc_ = alloc;
    offDirtyAll_ = true;  // resize clears — repaint everything
  }
  /// Render override: OFF path = blit; ON-by-default path = upstream walk.
  void render(Buffer& buffer) override {
    // ---- MBUF PATH (Task 3): styled window read + blit. The parts carry
    // the SPANS; the wrap produces STYLED ROWS directly (no plain-text
    // intermediate, no color reconstruction). The paint is
    // O(viewport cells); wide chars paint + skip. ----
    if (mbuf_on_ && width > 0) {
      mbuf_.formatAll(width);
      content_height = mbuf_.contentHeight() + 2;
      buffer.push_clip({x, y, width, height});
      const int maxOff = std::max(0, content_height - height);
      const int soff = std::min(scroll_offset, maxOff);
      auto rows = mbuf_.styledWindowRows(soff, height, width);
      for (int row = 0; row < height; ++row) {
        const int ly = y + row;
        int col = 0;
        if (row < (int)rows.size()) {
          for (const auto& cell : rows[(size_t)row]) {
            if (col >= width) break;
            Cell c;
            c.content = cell.content;
            // Span colors carry through; when the span's color is
            // DEFAULT (the theme-level fallbacks like foreground),
            // resolve against the widget's base — the same contract
            // Paragraph::render honors (the operator's color report:
            // theme.secondary IS a real Color and showed; foreground
            // is is_default and vanished without this fallback).
            c.fg_color = cell.fg.is_default
                             ? fg_color.resolve(Theme::current().foreground)
                             : cell.fg;
            c.bg_color = cell.bg.is_default
                             ? bg_color.resolve(Theme::current().panel_bg)
                             : cell.bg;
            c.bold = cell.bold;
            buffer.set(x + col, ly, c);
            if (cell.width == 2 && col + 1 < width) {
              Cell skip;
              skip.bg_color = cell.bg;
              buffer.set(x + col + 1, ly, skip);
              ++col;
            }
            ++col;
          }
        }
        for (; col < width; ++col) {
          Cell blank;
          buffer.set(x + col, ly, blank);
        }
      }
      buffer.pop_clip();
      return;
    }
    if (!offscreen_on_) {
      ScrollableVertical::render(buffer);
      return;
    }
    // --- OFFSCREEN PATH ---
    if (!off_ || offDirtyAll_ || offWidth_ != width) offscreenFullRepaint();
    // Dirty pump: repaint ONLY the rows whose region changed since the
    // last render (append-hook + layout-sync + in-place mutations).
    for (auto& r : offRows_) {
      if (r.dirty_y0 < 0 || !r.w) continue;
      // 2026-10-14 display-fix: re-read the row's height from the widget
      // (fitPara mutates fixed_height in place — the live reply and trio
      // rows GROW mid-stream; the cached r.h painted them clipped).
      const int newH = r.w->fixed_height > 0 ? r.w->fixed_height : 1;
      if (newH != r.h) {
        // Height changed: the rows below shift content-y. Full repaint is
        // the correct simple form (rare: in-place height changes only).
        r.h = newH;
        offDirtyAll_ = true;
        break;
      }
      paintChildOffscreen(r);
      r.dirty_y0 = -1; r.dirty_y1 = -1;
    }
    if (offDirtyAll_) offscreenFullRepaint();
    // Blit the [scroll_offset, scroll_offset+height) window into the live
    // buffer. Buffer::set is clip-gated; push the widget's viewport rect so
    // the blit respects the same clip discipline as upstream render.
    buffer.push_clip({x, y, width, height});
    const int h = height;
    const int maxOff = std::max(0, offContentH_ - h);
    const int soff = std::min(scroll_offset, maxOff);
    for (int row = 0; row < h; ++row) {
      const int cy = soff + row;
      const int ly = y + row;
      for (int col = 0; col < width; ++col) {
        buffer.set(x + col, ly, off_->get(col, cy));
      }
    }
    buffer.pop_clip();
  }

  bool on_event(const Event& e) override {
    if (e.is_mouse_event()) {
      // ---- MBUF mouse routing (fidelity step 4): the parts are the
      // layout truth under the buffer path (the child tree's geometry
      // is stale — layout() never runs there), so map the event's
      // CONTENT position to its part and forward with the widget placed
      // at its on-screen position (the geometry the tree's layout would
      // have assigned). The ClickableParagraph tap machine then runs on
      // real coordinates — tap-to-expand works by construction.
      // Consumed events still fall through the drag/anchor branches
      // below (press anchor + release re-arm are container-level side
      // effects, exactly like the tree path's combined dispatch).
      bool mbufConsumed = false;
      if (mbuf_on_ && !e.mouse_wheel() && e.x >= x && e.x < x + width &&
          e.y >= y && e.y < y + height) {
        const int cy = scroll_offset + (e.y - y);
        int walked = 0;
        for (int id = 0; id < mbuf_.parts(); ++id) {
          auto& p = mbuf_.part(id);
          if (!p.effectiveVisible()) continue;
          const int h = p.contentHeight();
          if (cy >= walked && cy < walked + h && p.widget) {
            p.widget->x = x;
            p.widget->y = y + (walked - scroll_offset);
            p.widget->width = width;
            p.widget->height = h;
            if (auto cont =
                    std::dynamic_pointer_cast<nexustui::Container>(p.widget))
              cont->layout();  // compound rows: children at real geometry
            mbufConsumed = p.widget->on_event(e);
            break;
          }
          walked += h;
        }
      }
      if (e.mouse_left() && !e.mouse_motion()) {
        drag_anchor_y_ = e.y;
      } else if (e.mouse_drag() && drag_anchor_y_ >= 0) {
        int dy = e.y - drag_anchor_y_;
        drag_anchor_y_ = e.y;
        if (dy != 0) {
          // PHASE 1 CLAMP UNIFICATION: the drag clamp uses the SAME tail
          // formula as the pin (tailOffset), so a following user's pinned
          // position is always INSIDE the drag's legal range — the pty
          // evidence measured drag clamp maxScroll=6 vs pin target=8 (the
          // +2 blank-row window), meaning a one-row drag SNAPPED 2 rows.
          // Unifying keeps the +2 window (the deliberate blank-under-content
          // design) while killing the disagreement.
          int maxScroll = tailOffset();
          int next = scroll_offset - dy;
          if (next < 0) next = 0;
          if (next > maxScroll) next = maxScroll;
          if (next != scroll_offset) {
            // Phase 0: the clamp disagreement is on trial — log BOTH the
            // drag clamp AND the pin target so any +2 window gap shows.
            traceScroll("drag: dy=" + std::to_string(dy) +
                        " offset " + std::to_string(scroll_offset) +
                        " -> " + std::to_string(next) +
                        " (drag clamp maxScroll=" +
                        std::to_string(maxScroll) +
                        ", pin target=" + std::to_string(tailOffset()) +
                        ")");
            scroll_offset = next;
            on_manual_scroll();  // user drag = manual: break tail-follow
            return true;
          }
          return true;
        }
        return true;
      } else if (e.mouse_release()) {
        drag_anchor_y_ = -1;
        // PHASE 1 BOTTOM-RELEASE RE-ARM: dragging TO the bottom and
        // releasing is an explicit "take me to the tail" gesture — the one
        // drag-side path allowed to re-arm follow (clears the sticky hold).
        if (scroll_offset >= tailOffset() - 1) {
          traceScroll("drag-release at bottom: explicit re-arm");
          on_rearm();
        }
      }
      // MBUF: non-wheel mouse events never reach the base's child walk —
      // the tree's geometry is stale under the buffer path (a stale-
      // positioned child could consume presses meant for empty space).
      // Wheel still falls through: handle_scrollbar_event (in the base)
      // is the transcript's wheel scroller.
      if (mbuf_on_ && !e.mouse_wheel()) return mbufConsumed;
    }
    return ScrollableVertical::on_event(e);
  }
  // Pin target: the bottom content row sits one row above the viewport's
  // last line (permanent blank under the content — it never presses
  // against the input row); 0 when everything fits. SINGLE SOURCE OF
  // TRUTH — scrollTail() calls pinTail() too, so the layout-time pin and
  // the callback-time pin can never disagree (two different formulas
  // toggling the offset by ±1 every frame was the scroll bounce).
  int tailOffset() const {
    if (height <= 0 || content_height <= height) return 0;
    return content_height - height + 2;  // +2 blank rows under the content
  }
  void pinTail() {
    if (follow() && height > 0) {
      const int target = tailOffset();
      if (scroll_offset != target) {
        // CHANGE-GATED: a pin that MOVES the viewport is the bounce signal;
        // identical re-pins (every layout frame while streaming) stay silent.
        traceScroll("pin: MOVE offset " + std::to_string(scroll_offset) +
                    " -> " + std::to_string(target) +
                    " (content_height=" +
                    std::to_string(content_height) + ", height=" +
                    std::to_string(height) + ")");
        scroll_offset = target;
      }
    } else if (!follow()) {
      // Manual-scroll hold: trace TARGET DRIFT under the user, not the
      // per-frame skip (a resize/stream growth moving the target while
      // held is the snap-back precondition — Issue 1 evidence).
      const int target = tailOffset();
      if (target != last_pin_trace_target_) {
        traceScroll("pin: SKIP (manual) offset=" +
                    std::to_string(scroll_offset) + ", target=" +
                    std::to_string(target) +
                    " (drifted under manual hold)");
        last_pin_trace_target_ = target;
      }
    }
  }
  /// Phase 0 trace dedup for the manual-hold SKIP branch (not behavior).
  int last_pin_trace_target_ = -1000000000;

  /// CPU PASS Phase 1: append hook — a child added while the offscreen path
  /// is on gets an OffRow entry (content-y assigned from the CURRENT tail).
  /// Called by the app's append paths (they all funnel through transcript->add).
  void offscreenAppend(const std::shared_ptr<Widget>& w) {
    if (!offscreen_on_) return;
    OffRow r;
    r.w = w;
    r.y = offContentH_;
    r.h = w->fixed_height > 0 ? w->fixed_height : 1;
    r.dirty_y0 = 0;
    r.dirty_y1 = r.h;
    offRows_.push_back(r);
    offscreenEnsure(offContentH_ + r.h);
    offContentH_ += r.h;
  }
  /// CPU PASS Phase 1: mark a row's offscreen region dirty (the live trio,
  /// click-to-expand, parked-block merges — the enumerated in-place set).
  void offscreenMarkDirty(const std::shared_ptr<Widget>& w) {
    if (!offscreen_on_) return;
    for (auto& r : offRows_) {
      if (r.w == w) {
        r.dirty_y0 = 0;
        r.dirty_y1 = r.h;
        return;
      }
    }
  }
  void layout() override {
    if (offscreen_on_ && !offDirtyAll_ && offWidth_ == width &&
        width > 0 && !offRows_.empty()) {
      // CPU PASS PHASE 2: SETTLED-ROW LAYOUT SKIP. With the offscreen
      // model in sync (same width, no pending full repaint), settled rows
      // NEVER move (append-only, content-y fixed at append) — upstream's
      // distribute_flex over ALL rows is pure waste. Walk ONLY the tail
      // region: assign the last k rows' screen geometry directly from the
      // offscreen model (y translated by scroll), refresh content_height,
      // and skip the upstream layout entirely. The k-window covers every
      // row that can legally change in place (the live trio, the live
      // reply row, click-to-expand toggles); a full repaint resets the
      // window first.
      const size_t kWindow = 8;
      const size_t n = offRows_.size();
      const size_t start = n > kWindow ? n - kWindow : 0;
      // Assign the LAST kWindow rows the same geometry upstream would:
      // x/width from the container, height from the offscreen model.
      int effWidth = width;
      for (size_t i = start; i < n; ++i) {
        auto& ch = children_[i];
        auto& r = offRows_[i];
        if (!ch || !r.w) continue;
        ch->update_responsive();
        ch->x = x;
        ch->y = y - scroll_offset + r.y;
        ch->width = r.w->fixed_width > 0
                        ? r.w->fixed_width
                        : effWidth;
        ch->height = r.h;
      }
      // content_height stays authoritative: the offscreen model's sum.
      content_height = offContentH_;
      pinTail();
      return;
    }
    ScrollableVertical::layout();
    pinTail();
    if (offscreen_on_) {
      // Keep the offscreen model in sync after every FULL layout: upstream
      // just assigned each child's y (translated by scroll). Re-derive each
      // row's content-y + height from the upstream geometry so the two
      // models can never disagree; rows whose y/h CHANGED get their
      // offscreen region marked dirty. (Full layouts still happen at
      // resize/first paint/append bursts; the skip path above handles the
      // steady-state streaming frame.)
      int cy = 0;
      for (size_t i = 0; i < children_.size() && i < offRows_.size(); ++i) {
        auto& ch = children_[i];
        if (!ch || !ch->visible) continue;
        OffRow& r = offRows_[i];
        r.w = ch;
        if (r.y != cy || r.h != ch->height) {
          r.y = cy; r.h = ch->height;
          r.dirty_y0 = 0; r.dirty_y1 = ch->height;
        }
        cy += ch->height;
      }
      offscreenEnsure(cy);
      offContentH_ = cy;
    }
  }
};

}  // namespace

// nexus-agent entry point: load config, start the Agent core, run the TUI.
// All widget mutation happens on the main thread; agent events arrive via
// App::post from the worker thread (nexustui guarantees thread-safe post).
// The look comes from nexus::themeFromName(cfg.theme) (src/tui/theme.h) —
// data, not a hardcoded block — and can be switched live with `/theme`.
// SIGTERM trampoline for serve mode: McpServer::setStopRequested is
// async-signal-safe (volatile sig_atomic_t store).
static mcp::McpServer* g_mcpServe = nullptr;
static void mcpServeTermHandler(int) {
  if (g_mcpServe) g_mcpServe->setStopRequested();
}

int main(int argc, char** argv) {
  Logger::log("nexus-agent starting", Logger::INFO, "main");

  // --- CLI args -------------------------------------------------------------
  // --config PATH: load an alternate base config (default ./config.json with
  //   ./config.local.json overlay). Needed for test rigs pointing the app at a
  //   fake provider.
  // --session NAME / --session=NAME: use (and create if new) a named session.
  // --resume / -c/--continue: resume the most-recently-used session.
  std::vector<std::string> argsView(argv + 1, argv + argc);
  std::string sessionArg;
  bool resumeLast = false;
  std::string configPath = "config.json";
  std::string configOverlay = "config.local.json";
  bool serveMode = false;
  for (size_t i = 0; i < argsView.size(); ++i) {
    const std::string& a = argsView[i];
    if (a == "--session" && i + 1 < argsView.size()) {
      sessionArg = argsView[++i];
    } else if (a.rfind("--session=", 0) == 0) {
      sessionArg = a.substr(10);
    } else if (a == "--resume" || a == "-c" || a == "--continue") {
      resumeLast = true;
    } else if (a == "--config" && i + 1 < argsView.size()) {
      configPath = argsView[++i];
      // If the base path is custom, the overlay defaults to "<base>.local.json"
      // unless explicitly given.
      configOverlay = configPath + ".local.json";
    } else if (a.rfind("--config=", 0) == 0) {
      configPath = a.substr(9);
      configOverlay = configPath + ".local.json";
    } else if (a == "--mcp-serve") {
      serveMode = true;
    }
  }

  // --- MCP serve mode (Stage 1 outbound, plans/2026-09-30-mcp-bridge-*
  // design.md) ----------------------------------------------------------
  // Speak the Model Context Protocol over stdio instead of booting the
  // TUI/actor: same dlopen tool path, curated surface (mcp.expose), NO
  // database, NO LLM client, NO API keys on this path. stdout carries only
  // protocol ndjson; diagnostics go to the per-run log. Serial loop; the
  // spawning client owns the process group (SIGINT ignored, stdin EOF is
  // the primary shutdown; SIGTERM is honored at the next line boundary).
  if (serveMode) {
    signal(SIGINT, SIG_IGN);
    agent::Config mcfg;
    if (!agent::loadConfig(configPath, configOverlay, mcfg)) {
      Logger::log("config invalid; serve mode refused", Logger::ERROR,
                  "main");
      return 1;
    }
    auto tm = std::make_shared<nexus::ToolManager>();
    tm->setPluginLibDir(mcfg.toolsLibDir);
    const auto serveReport =
        tm->loadFromFile(mcfg.toolsConfigPath, /*force=*/true);
    if (!serveReport.ok) {
      Logger::log("tools manifest load failed; serve mode refused",
                  Logger::ERROR, "main");
      return 1;
    }
    if (!serveReport.failedNames.empty()) {
      // Not fatal — the surface filter already hides unloadable tools —
      // but a half-broken tools/lib must be loud in the log.
      std::string failed;
      for (const auto& n : serveReport.failedNames) failed += " " + n;
      Logger::log("mcp serve mode: " +
                      std::to_string(serveReport.failedNames.size()) +
                      " plugin(s) failed to load:" + failed,
                  Logger::WARN, "mcp");
    }
    mcp::McpServer server(tm, mcfg.mcpExpose);
    g_mcpServe = &server;
    signal(SIGTERM, mcpServeTermHandler);
    Logger::log("mcp serve mode: " +
                    std::to_string(tm->getToolsJson(false).size()) +
                    " tools available; surface per mcp.expose",
                Logger::INFO, "mcp");
    return server.run(std::cin, std::cout);
  }

  agent::Config cfg;
  if (!agent::loadConfig(configPath, configOverlay, cfg)) {
    Logger::log("config invalid — copy config.example.json to config.json "
                "and fill in providers",
                Logger::ERROR, "main");
    return 1;
  }

  // Session resolution happens BEFORE the agent locks the DB — the session id
  // decides conversation-history reads in generate() and every remember write.
  {
    nexus::ContextManager ctx(cfg.dbPath);
    if (!sessionArg.empty()) {
      // --session NAME
    } else if (resumeLast) {
      auto sessions = ctx.listSessions();
      if (!sessions.empty()) {
        sessionArg = sessions.front().first;
      }
    }
  }

  Theme::set_theme(nexus::themeFromName(cfg.theme));
  App app;
  // Single-keyboard-consumer app (opencode `autoFocus: false` pattern):
  // the Input is the ONLY keyboard consumer — taps must never move or
  // clear focus. Tap-to-expand, scrolling, dialogs all work; typing
  // always lands in the input.
  app.focus_on_click = false;  // taps never steal Input focus

  // --- agent core (constructed before the TUI so the status bar can read it) --
  agent::Agent agent(cfg);
  if (!sessionArg.empty()) {
    agent.startWithSession(sessionArg);  // --session / --resume resolved above
  }

  auto root = std::make_shared<Vertical>();

  // === main row: conversation only ===========================================
  // File-tree sidebar REMOVED (2026-09-22): 28 columns reclaimed for the
  // transcript, one fewer focus target in the tap dispatch path, one fewer
  // container in the layout. Paths enter via typed prompts; the agent
  // resolves content through tools.
  auto main_row = std::make_shared<Horizontal>();

  // === main column: transcript + prompt =====================================
  auto main_area = std::make_shared<Vertical>();

  // Tail-follow policy: shared by TailScroll's layout-time pin and the
  // immediate scrollTail() below. Declared here so the transcript's follow
  // hook can capture it.
  /// PHASE-1 STICKY HOLD (plans/2026-10-13-scroll-stability-design.md): a
  /// drag sets a sticky manual hold — the position-based re-derivation
  /// can NEVER re-arm follow while held (phone trace 20:39:39: content
  /// collapsed to target<=0, stale offset 193 re-armed follow and the pin
  /// annihilated the user's position; plus two more re-arms at 20:40:36
  /// and 20:40:47). Only EXPLICIT gestures clear the hold: End key,
  /// submit, drag-release at the bottom, turn start. UI-thread only.
  bool followTail = true;
  bool manualHold = false;

  /// Explicit-gesture re-arm (End/submit/bottom-release/turn start):
  /// clears the sticky hold AND re-arms follow — the ONLY paths allowed
  /// to re-arm.
  auto rearmFollow = [&]() {
    manualHold = false;
    followTail = true;
    traceScroll("rearm: explicit gesture (hold cleared, follow re-armed)");
  };
  // Transcript: scrolling list of fitted, styled message paragraphs, framed.
  auto transcript = std::make_shared<TailScroll>();
  transcript->offscreen_on_ = std::getenv("NEXUS_OFFSCREEN") != nullptr;
  if (transcript->offscreen_on_)
    Logger::log("NEXUS_OFFSCREEN=1 — content-space offscreen path ACTIVE",
                Logger::INFO, "main");
  transcript->mbufEnable();
  Logger::log(transcript->mbuf_on_
                  ? "MessageBuffer transcript path ACTIVE (THE path; "
                    "NEXUS_MBUF=0 = transition escape to the legacy walk)"
                  : "NEXUS_MBUF=0 — LEGACY widget-tree walk ACTIVE "
                    "(transition escape; buffer path disabled)",
              Logger::INFO, "main");
  transcript->follow = [&followTail]() { return followTail; };
  /// Drag sets the sticky hold (Phase 1): breaks follow AND parks it —
  /// the position-based re-derivation checks manualHold and must not
  /// flip follow back on while the user is scrolled away.
  transcript->on_manual_scroll = [&followTail, &manualHold]() {
    followTail = false;
    manualHold = true;
  };
  /// PHASE 1: bottom-release is the drag's only explicit re-arm path.
  transcript->on_rearm = [&rearmFollow]() { rearmFollow(); };
  transcript->tab_stop = false;  // passive scroll area; don't enter Tab cycle
  // THE transcript container must NOT be focusable: ScrollableVertical's
  // constructor opts IN (focusable = true), so with every row widget
  // non-focusable, App::run's global click-to-focus walk climbs to THIS
  // container on any transcript tap — focus left the Input and typed text
  // vanished. Non-focusable container → tap finds nothing → the Input (the
  // only focusable consumer) keeps focus. Matches the original library
  // behavior for every region outside the prompt.
  transcript->focusable = false;
  // Borderless transcript: no frame/title; the panel_bg tint separates it
  // from the sidebar and prompt (claude-code's flat surface look).
  // UNIFORM PADDING: one structural inset instead of per-row hacks, so
  // every row type (you-band, ●, ↳, ✻, ∴) shares one alignment.
  auto convo_pad = std::make_shared<Horizontal>();
  auto left_pad = std::make_shared<Label>(StyledText(" "));
  auto right_pad = std::make_shared<Label>(StyledText(" "));
  // 2-column padding each side (operator spec 2026-10-11: 67-col screen
  // → 63-col transcript). Nothing paints within 2 cells of either edge,
  // so no glyph drift, terminal clip zone, or transient mid-word
  // streaming delta can ever READ as edge truncation.
  left_pad->fixed_width = 2;
  right_pad->fixed_width = 2;
  for (auto* pad : {left_pad.get()}) {
    pad->fixed_height = 0;  // stretches with the row; it's chrome
    pad->selectable = false;
    pad->focusable = false;
  }
  transcript->scrollbar_visible_ = false;  // no glyphs, no reserve
  convo_pad->add(left_pad);
  convo_pad->add(transcript);
  convo_pad->add(right_pad);
  auto convo_box = std::make_shared<Vertical>();
  convo_box->add(convo_pad);
  main_area->add(convo_box);

  auto& theme = Theme::current();

  auto fitPara = [&transcript](std::shared_ptr<Paragraph> p, int w = -1) {
    // 2026-10-10: NO scrollbar reserve — the vendored ScrollableVertical
    // now reserves the column ONLY when the scrollbar is painted (it is
    // invisible in this app), so measure width == paint width exactly.
    // The old unconditional sb=1 double-reserved: lines wrapped one cell
    // narrower than they painted = the asymmetric left-more/right-more
    // margins the operator reported.
    fitParagraph(p, w > 0 ? w : transcript->width);
    // Pin the LAYOUT width to the measure width: the paint re-wraps at
    // the para's realized width, so any drift re-wraps mid-stream and
    // the measured height lies. max_width caps the layout clamp —
    // measure width == paint width for every caller.
    p->max_width = w > 0 ? w : transcript->width;
  };
  // Horizontal gutter row (claudex Box pattern): [gutter Label][body
  // Paragraph]. Multibyte glyphs (●, ∴, ↳) live in the gutter widget, ISOLATED
  // from colored body spans — Paragraph's span-boundary math stays simple and
  // the glyph never sits inside a styled span. The row is one transcript
  // child; its fixed_height mirrors the body's wrapped line count.
  struct GutterRow {
    std::shared_ptr<Horizontal> row;
    std::shared_ptr<Label> gutter;
    std::shared_ptr<Paragraph> body;
  };
  auto makeGutterRow = [&](const std::string& glyph, Color glyphColor,
                           int gutterWidth, const StyledText& bodyText,
                           bool clickableBody = false) {
    auto g = std::make_shared<Label>(StyledText(glyph));
    g->fg_color = glyphColor;
    g->fixed_width = gutterWidth;
    g->fixed_height = 1;
    g->focusable = false;  // chrome only; rows must not enter the Tab cycle
    g->tab_stop = false;
    g->selectable = false;
    std::shared_ptr<Paragraph> p =
        clickableBody ? std::make_shared<ClickableParagraph>(bodyText)
                      : std::make_shared<Paragraph>(bodyText);
    p->tab_stop = false;
    p->focusable = false;   // never steals App-level focus
    p->selectable = false;   // nor WIDGET-level (Paragraph mouse-press
                             // set_focus steal — see appendPara note)
    // Preserve whitespace: agent replies embed fenced code and tool results
    // carry indented output — the default wrap mode normalizes both into
    // flush-left soup. Safe since the vendored char-count span fix.
    p->preserve_whitespace = true;
    // Fit against the post-gutter width (fallback before first layout).
    auto row = std::make_shared<Horizontal>();
    row->add(g);
    row->add(p);
    row->tab_stop = false;
    row->focusable = false;
    return GutterRow{row, g, p};
  };
  // Follow tail: ScrollableVertical NEVER clamps scroll_offset itself, so the
  // viewport must be pinned to (content_height - height). Setting it to the
  // bare content_height overshoots past the last line → blank transcript.
  // content_height is only meaningful post-layout, so the flush timer (which
  // runs between frames) calls this after every layout; here it also does a
  // best-effort immediate clamp.
  //
  // `followTail` implements scrollback: if the user scrolls up (keys/wheel),
  // we stop pinning and DON'T yank them to the bottom every 80ms (that was
  // the "can't scroll" bug). Any movement to the bottom re-arms the pin.
  // (TailScroll re-pins exactly at layout time; this lambda is the
  // best-effort immediate pin for mid-callback appends.)
  auto scrollTail = [&]() {
    // NO immediate pin: content_height is only refreshed at layout(), so
    // pinning from callbacks used stale geometry — the pin landed 1-2 rows
    // short, then layout re-pinned: visible jitter and inconsistent bottom
    // padding. TailScroll::layout() (runs on EVERY render) is the single
    // authoritative pin.
  };
  // Add a fixed-height styled paragraph + follow tail. Returns it (live rows).
  // Reflow rows when the transcript's real width changes (resize /
  // soft-keyboard pop). Rows are fitted at add time; a resize re-fits every
  // row once — on the next paint after the width actually changed.
  int seenWidth = 0;          // last refitted transcript width
  int seenHeight = 0;         // last seen viewport height (KB pop/hide)
  auto refitOnResize = [&]() {
    if (transcript->width <= 0 || transcript->width == seenWidth) return;
    seenWidth = transcript->width;
    for (const auto& ch : transcript->get_children()) {
      if (auto p = std::dynamic_pointer_cast<Paragraph>(ch)) {
        fitPara(p);
      } else if (auto row = std::dynamic_pointer_cast<Horizontal>(ch)) {
        const auto& kids = row->get_children();
        if (kids.size() == 2) {
          if (auto bp = std::dynamic_pointer_cast<Paragraph>(kids[1])) {
            const int gw = kids[0]->fixed_width;
            fitPara(bp, transcript->width - gw);
            row->fixed_height = bp->fixed_height;
          }
        }
      }
    }
    scrollTail();
  };

  auto appendPara = [&](const StyledText& st) -> std::shared_ptr<Paragraph> {
    refitOnResize();  // rows added before first layout / after a resize
    auto p = std::make_shared<Paragraph>(st);
    p->tab_stop = false;
    p->focusable = false;  // never steals App-level focus
    p->selectable = false;  // never steals WIDGET-level focus either:
                            // Paragraph's mouse-press path set_focus()es
                            // itself whenever selectable — the static
                            // focused_widget_ swap that killed typing
    fitPara(p);
    transcript->add(p);
    transcript->offscreenAppend(p);  // CPU PASS Phase 1: fixed content-y at append
    // MBUF fidelity step 2: the part's ENGINE is the widget itself (the
    // Paragraph renders into the part's buffer at wrapAt; spans feed it).
    {
      auto& part = transcript->mbuf_.part(transcript->mbufAppendPart(p));
      part.spans = st;
      part.widget = p;
    }
    scrollTail();
    return p;
  };
  // Add a gutter row to the transcript: fits the body, pins the row height,
  // appends, follows tail. Glyph convention (claudex):
  //   "● "   — agent text / tool calls (dot color = state)
  //   "  ↳  " — tool result (dim; indented continuation)
  //   "✻ "   — system/info note (dim)
  // The glyph lives in its own Label widget, so the gap between glyph and
  // text is a widget boundary — it can never collapse or be eaten by
  // wrapping/whitespace normalization the way a leading multibyte span can.
  // One blank row before block-ish rows (opencode's alwaysSeparate):
  // agent text, tool-call starts, system notes, user rows, thinking
  // headers. Tool RESULT rows (↳) skip it — they hug their call row.
  auto gapBeforeBlockRow = [&]() {
    if (transcript->get_children().empty()) return;
    auto blank = std::make_shared<Paragraph>(StyledText());
    blank->tab_stop = false;
    blank->focusable = false;
    blank->selectable = false;
    blank->fixed_height = 1;
    transcript->add(blank);
    transcript->offscreenAppend(blank);  // CPU PASS Phase 1
    // MBUF step 2: the blank Paragraph is the gap part's engine.
    transcript->mbuf_.part(transcript->mbufAppendPart(blank)).widget = blank;
  };

  auto addGutterRow = [&](const std::string& glyph, Color glyphColor,
                          const StyledText& bodyText, bool clickableBody = false,
                          bool blockGap = true) {
    if (blockGap) gapBeforeBlockRow();
    // Gutter width in CELLS (glyph strings are UTF-8: bytes != cells).
    int gw = 0;
    for (const auto& ci : prepare_text_for_render(glyph))
      gw += std::max(1, ci.display_width);
    auto gr = makeGutterRow(glyph, glyphColor, gw > 0 ? gw : 2, bodyText,
                            clickableBody);
    int rowW = transcript->width > 0
                   ? transcript->width - gr.gutter->fixed_width
                   : transcript->width;
    fitPara(gr.body, rowW);
    gr.row->fixed_height = gr.body->fixed_height;
    transcript->add(gr.row);
    transcript->offscreenAppend(gr.row);  // CPU PASS Phase 1: gutter rows get content-y too
    // MBUF fidelity step 2: the compound row IS the part's engine — the
    // [gutter Label][body Paragraph] Horizontal renders the glyph + the
    // wrapped body itself (the deleted hangIndent span-assembly was the
    // parallel reimplementation). The body child carries content; live
    // appends go set_styled(body) + part.markDirty() (see the reply tail).
    transcript->mbuf_.part(transcript->mbufAppendPart(gr.row)).widget = gr.row;
    scrollTail();
    return gr;
  };
  // MiniHighlight theme (opencode palette) — shared by reasoning (0.6
  // alpha "subtle" mode) and reply markdown (full alpha).
  auto miniTheme = []() { return nexus::MiniTheme{}; };

  // Agent prose row: white dot + body text.
  auto addAgentRow = [&](const std::string& text) {
    // Assistant prose is markdown — headings/fences/inline code all render
    // through MiniHighlight at full alpha (opencode's message look).
    StyledText body;
    nexus::appendSpans(body, nexus::renderMarkdown(text, miniTheme(),
                                        theme.foreground, nullptr, 1.0));
    return addGutterRow("● ", theme.foreground, body);
  };

  // Styled transcript line (claudex roles, no "role: " labels):
  //   "you"    — grey background band, bare text (claudex user row)
  //   "agent"  — plain body via the ● gutter row
  //   "!error" — red "✗ " gutter row
  //   "·info"  — dim "✻ " gutter system-note row
  //   "·cmd"   — amber "[cmd] " (operator-visible command feedback)
  //   "·help"  — dim operator dump
  auto appendLine = [&](const std::string& who, const std::string& text) {
    if (who == "you" || who == "·cmd" || who == "·help" || who == "agent")
      gapBeforeBlockRow();
    if (who == "·info")
      return addGutterRow("✻ ", theme.secondary,
                          StyledText().colored(text, theme.secondary)).body;
    if (who == "!error")
      return addGutterRow("✗ ", theme.error,
                          StyledText().colored(text, theme.error)).body;
    StyledText st;
    if (who == "you") {
      // Operator rows: plain band + leading space. No glyph — the ❯ was
      // East-Asian-AMBIGUOUS width: nexustui painted it 2-cell (skip cell eats
      // the following space) while fonts render it narrow, which showed as
      // "❯w" with color bleeding into the text. The input rail is the
      // affordance now.
      st.colored(" " + text, theme.foreground);
    } else if (who == "agent") {
      st.colored(text, theme.foreground);
    } else if (who == "·cmd") {
      st.colored_bold("[cmd] ", theme.warning).add(text);
    } else if (who == "·help") {
      // Help/usage dump: dim but not italic (it's operator-facing, not noise).
      st = dimStyled(text);
    } else {
      st = dimStyled("- " + text);
    }
    auto p = appendPara(st);
    if (who == "you") {
      // Grey background band for operator input — claudex's
      // userMessageBackground rgb(55,55,55). Paragraph fills the whole row bg
      // when bg_color is non-default, so our message reads as a raised grey
      // slab against the pure-black transcript, exactly like Claude Code.
      p->bg_color = Color(55, 55, 55);
      // PRESERVE the leading pad (and any exact spacing the operator typed):
      // the default wrap mode normalizes whitespace, which ate the leading
      // space entirely. Safe since the vendored char-count span fix — the
      // old "bleed" artifact was the byte-offset bug, not preserve mode.
      // Refit after the flag flip so the height matches the new wrapping.
      p->preserve_whitespace = true;
      // EVERY line padded off the band's left edge, not just the first —
      // hanging_indent shifts wrapped + subsequent lines one cell in.
      p->hanging_indent = 1;
      fitPara(p);
    }
    return p;
  };


  // Prompt row inside a rounded frame: NO glyph (the ❯ was East-Asian-width
  // ambiguous — nexustui measured "❯ " as 2 cells but painted it wide, which
  // collided with the Input's first cells and read as "text writing behind
  // the cursor"). The frame + a one-cell pad is the structure instead.
  //
  // The pad keeps typed text one cell off the frame edge; the placeholder
  // keeps its own LEADING SPACE for the same reason — nexustui paints the
  // solid cursor block at the Input's x+0 when empty, and the pad does NOT
  // shield that cell (the leading space does).
  // Prompt row: a colored LEFT RAIL (1-cell strip) instead of a frame —
  // matching rails on the input row and the status bar read as one
  // connected bottom panel. The rail brightens violet while the input is
  // focused, dims to the hairline grey otherwise (reflectFocus below).
  // No pad glyph: typed text starts one cell in, behind the rail.
  auto prompt_rail = std::make_shared<Label>(StyledText(" "));
  prompt_rail->selectable = false;  // non-interactive chrome
  prompt_rail->focusable = false;   // MUST NOT grab focus (see gutter note:
                                    // collect_focusables order would steal it)
  prompt_rail->fixed_width = 1;
  auto input = std::make_shared<Input>();
  input->placeholder = " Message the agent…";
  input->cursor_color = theme.foreground;  // white cursor, not the orange accent
  // Word-wrap the input (2026-10-11 engine re-implementation): wraps at
  // word boundaries at the input's realized width; the model is cached
  // and is the SINGLE source for the row count the render paints.
  input->multiline = true;
  auto prompt_box = std::make_shared<Horizontal>();
  auto prompt_right_pad = std::make_shared<Label>(StyledText(" "));
  // Operator spec (2026-10-11): the input wraps at 64 columns on a
  // 67-col screen — text spans cols 1..64, the rail owns col 0, and
  // TWO columns stay clear at the right edge (padding you can see,
  // and nothing can read as touching the edge).
  prompt_right_pad->fixed_width = 2;
  prompt_right_pad->selectable = false;
  prompt_right_pad->focusable = false;
  prompt_box->fixed_height = 1;
  prompt_box->add(prompt_rail);
  prompt_box->add(input);
  prompt_box->add(prompt_right_pad);

  input->on_change = [&, input, prompt_box](const std::string& v) {
    // Row count from the ENGINE (word-wrap, cached model) — the same
    // number the render paints, never a second opinion. Rail AND pad
    // track it too: their flex share is ZERO once the input's
    // fixed_height consumes the box (distribute_flex), which left the
    // wrapped rows' pad columns unpainted — the "black bar at the
    // right edge of the wrapped line" (operator report).
    input->fixed_height = std::max(1, input->wrapped_line_count());
    prompt_rail->fixed_height = input->fixed_height;
    prompt_right_pad->fixed_height = input->fixed_height;
    prompt_box->fixed_height = input->fixed_height;
  };

  // Focus affordance: BOTH rails (input + status) follow input focus — the
  // connected-rail panel glows violet while typing, dims in dialogs.
  auto status_rail = std::make_shared<Label>(StyledText(" "));
  status_rail->selectable = false;
  status_rail->focusable = false;
  status_rail->fixed_width = 1;
  auto reflectFocus = [&]() {
    const Color rail =
        input->has_focus() ? Theme::current().border_focus : Theme::current().border;
    prompt_rail->bg_color = rail;
    status_rail->bg_color = rail;
    // Operator ruling: the input ROW renders edge-to-edge in the input
    // panel background; only the TEXT is inset (wraps at 64). The pad
    // columns carry input_bg — NOT the terminal black (black bar) and
    // NOT the rail tint (the row must read as one grey panel).
    prompt_right_pad->bg_color = Theme::current().input_bg;
  };
  bool lastFocused = true;  // cache so we only repaint on a real transition

  main_row->add(main_area);
  root->add(main_row);
  // Bottom panel: input row + status row, both full width, both carrying
  // the rail at the far left.
  root->add(prompt_box);

  // === status bar: spinner · model · <gap> · tokens · hint =================
  // Layout: left cluster (spinner, model+effort) hugs the left edge; a
  // flexible filler section fills the middle (PinnedStatusBar subclass —
  // width self-syncs at render time, no library patch); the right cluster
  // (token meter, ctrl+p hint) pins to the right edge, with the filler's
  // own "│" separators framing the gap.
  auto status = std::make_shared<PinnedStatusBar>();
  // Bare pipe separator: spacing is baked into each section's content so the
  // spinner cell is symmetric instead of inheriting a leading space.
  status->separator = "│";
  status->add_section({}, 3, Alignment::Center);  // [0] spinner, " ● "
  status->add_section({}, 0, Alignment::Left);    // [1] model · effort
  status->add_section({}, 0, Alignment::Left);    // [2] FLEX FILLER (pinned)
  status->fillIdx = 2;
  status->add_section({}, 0, Alignment::Center);  // [3] context gauge (right)
  status->add_section({}, 0, Alignment::Right);   // [4] hint (right edge)
  const char* kBrailleFrames[] = {"⠋", "⠙", "⠹", "⠸", "⠼",
                                  "⠴", "⠦", "⠧", "⠇", "⠏"};
  const int kBrailleN = 10;
  int spinPos = 0;
  std::atomic<bool> busyNow{false};   // tracking busy for the flush timer
  std::atomic<bool> pendingAsk{false}; // set when a question is pending user
                                       // input (from AgentEvent::AskQuestion)

  // Render the spinner + counters. Called on state changes (BusyChanged) and
  // from the flush timer (every ~80ms while busy) to advance the spinner.
  // `tickSpinner=true` advances the braille frame; we tick only when the flush
  // timer is refreshing mid-turn, not when BusyChanged transitions the state.
    auto setStatus = [&status, &cfg, &spinPos, &kBrailleFrames, &busyNow,
                    &agent](bool busy, bool tickSpinner) {
    auto& th = Theme::current();
    busyNow.store(busy);
    std::string icon = busy ? kBrailleFrames[spinPos % kBrailleN]
                            : "●";  // filled circle when idle
    // Busy spinner is the one place motion + the signature violet accent
    // meet; idle settles to a calm green dot.
    // Spinner at ONE space total (2026-10-10 operator directive): the
    // status_rail cell IS the single leading space — no second in-section
    // pad. Matches the thinking header's ∴ alignment.
    status->sections[0].styled_content =
        StyledText().colored_bold(icon, busy ? th.primary : th.success);
    if (busy && tickSpinner) spinPos++;

    // Provider/vendor + model, humanized ("deepseek-ai/deepseek-v4-pro-0813"
    // -> "DeepSeek V4 Pro 0813"). No path prefix, no full provider name.
    auto humanize = [](std::string s) {
      auto slash = s.find_last_of('/');
      if (slash != std::string::npos) s = s.substr(slash + 1);
      bool capNext = true;
      for (auto& c : s) {
        if (c == '-' || c == '_') { c = ' '; capNext = true; }
        else if (capNext) { c = (char)toupper((unsigned char)c); capNext = false; }
      }
      return s;
    };
    std::string modelName = humanize(cfg.llama.model);

    // Reasoning effort label (free-form passthrough; show only when set).
    std::string effort = cfg.llama.providers.empty()
                             ? std::string()
                             : cfg.llama.providers[0].reasoningEffort;

    std::string title = modelName;
    if (!effort.empty()) title += " · " + effort;
    // Model identity reads in bold foreground — the brightest non-accent
    // element in the bar so the name stands out against the dim grind of
    // counters and hints.
    status->sections[1].styled_content =
        StyledText().colored_bold(" " + title + " ", th.foreground);

    // Context gauge = TOTAL prompt tokens of the most recent request / model
    // context window (prompt_tokens = uncached + cache-read). The total is the
    // real window occupancy: grows monotonically within a turn, DROPS on
    // compaction. Compact form only: "44.5K/1M 22%" — in/out breakdown lives
    // in logs, not chrome. Window unresolved (0) shows "?" instead of a fake %.
    auto u = agent.usageTotals();
    // Compact token counter: one decimal, no trailing ".0", no fp garbage
    // (21.500000K → 21.5K). Rounds to nearest 0.1K. 1M+ → "1.5M".
    auto pretty = [](long long n) {
      if (n >= 1000000) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%.1fM", n / 1000000.0);
        std::string s = buf;
        auto dot = s.find('.');
        if (s.substr(dot) == ".0M") s = s.substr(0, dot) + "M";
        return s;
      }
      if (n < 1000) return std::to_string(n);
      double k = n / 1000.0;
      char buf[24];
      std::snprintf(buf, sizeof(buf), "%.1fK", k);
      std::string s = buf;
      auto dot = s.find('.');
      if (s.substr(dot) == ".0K") s = s.substr(0, dot) + "K";
      return s;
    };
    // Monotonic occupancy: providers re-tokenize the same history
    // differently (glm vs kimi vs deepseek), so the raw per-request count
    // could DROP after a model switch and read like lost context. The
    // gauge shows the session PEAK and only ever falls at compaction /
    // model change / session switch (which reset the peak).
    const long long used = u.peakWindowTokens;
    long long maxTok = agent.maxContextTokens();
    int pct = maxTok > 0 ? (int)(used * 100 / maxTok) : 0;
    if (pct > 99) pct = 99;
    char ctx[96];
    if (maxTok > 0)
      std::snprintf(ctx, sizeof(ctx), " %s/%s %d%% ", pretty(used).c_str(),
                    pretty(maxTok).c_str(), pct);
    else
      std::snprintf(ctx, sizeof(ctx), " %s/? ", pretty(used).c_str());
    // Context gauge color-codes the pressure level: green (roomy) → amber
    // (creeping up) → red (near the window). The gradient is the one
    // non-accent use of color in the bar, reserved for genuine risk signal.
    Color gauge = pct >= 80 ? th.error
                   : pct >= 50 ? th.warning
                               : th.success;
    // Dim the gauge color slightly so it reads as a meter, not an alert,
    // except when it actually crosses into error territory (full saturation).
    if (pct < 80) gauge = Color((gauge.r + th.foreground.r) / 2,
                                (gauge.g + th.foreground.g) / 2,
                                (gauge.b + th.foreground.b) / 2);
    status->sections[3].styled_content = StyledText().colored(ctx, gauge);

    // [4] hint: one binding only. Trailing space pads it off the right edge.
    status->sections[4].styled_content =
        dimStyled(" ctrl+p commands ");
    // (The [2] filler width self-syncs at render time — PinnedStatusBar.)
  };
  status->tab_stop = false;
  // Status row: rail + bar (bar flexes the remaining width). The rail
  // matches the input row's — one connected bottom panel.
  auto status_row = std::make_shared<Horizontal>();
  status_row->fixed_height = 1;
  status_row->add(status_rail);
  status_row->add(status);
  root->add(status_row);
  setStatus(false, /*tickSpinner=*/false);

  // === per-turn live widgets + stream buffers ================================
  TurnFeed feed;
  std::shared_ptr<Paragraph> thinkingPara;    // live "thinking" header para
  std::shared_ptr<Paragraph> liveReplyPara;   // live reply body (text only)
  std::shared_ptr<Horizontal> liveReplyRow;   // its "● " gutter row container
  std::chrono::steady_clock::time_point turnStart;
  // Per-SEGMENT clock: reset at turn start AND at every thinking
  // segment boundary (tool-call collapse) — the header counts THIS
  // segment's thinking time, not the cumulative turn (opencode shows
  // per-part durations too).
  std::chrono::steady_clock::time_point segmentStart;
  bool liveConsumed = false;  // final ReplyChunk overwrote the live block
  /// Once-per-reply park arm (2026-10-12): the content-arrival park fires
  /// ONCE per reply row, not per content delta — GLM interleaves reasoning
  /// and content at the delta level (~2 alternations/sec), and a per-delta
  /// park fragmented one logical round into a ∴ header per word. Armed at
  /// turn start and at every reply-row reset; disarmed by the first
  /// content-arrival park. Later reasoning bursts merge into ONE live
  /// segment below the reply and park at the next round boundary.
  bool replyParkArmed = true;

  // Collapsible thinking blocks (claudex pattern): while the model thinks the
  // block is a live header only; on turn end it collapses to a one-line
  // MessageBuffer pattern (qt-irc-test): raw deltas append to the feed,
  // `dirty` gates rendering to once-per-change, and the vendored Paragraph
  // caches stream+wrap per content version — repaints cost zero. The
  // settled block parks as "+ Thought: <title> · <duration>" (opencode
  // ReasoningHeader); the keybind/command expand to the full body.
  // the italic rendering is the only thing that marks the body as thought
  // output, since the header and body share the dim placeholder tint).
  bool showThinking = false;
  struct ThinkBlock {
    std::shared_ptr<Paragraph> para;
    std::string full;     // full reasoning text (for the expanded view)
    std::string summary;  // "Thought for Xs · N tokens" (timing preserved)
  };
  std::vector<ThinkBlock> collapsedThink;

  // Mid-turn Info/tool events are DEFERRED here instead of appended
  // (The old pendingRows deferral queue is GONE: event-driven painting via
  // App::post means the thinking header paints on the first reasoning
  // delta, so tool/Info rows that arrive later always land below it —
  // deterministic order with zero queuing.)

  // UI-side prompt queue (kimi-code queue semantics): Enter while a turn is
  // busy parks the text here — NOT on the worker mailbox, so Ctrl+S can
  // scoop it up into a steer. Turn-end (BusyChanged "0") dispatches the FIFO
  // head as a fresh prompt automatically. UI-thread only.
  std::deque<std::string> queuedPrompts;

  // Live tool rows this turn: ToolCallStart appends a "● name(args)" row
  // with a dim pending dot; ToolCallEnd recolors its dot (green/red) and
  // appends the indented result row. Sequential single-threaded tool loop,
  // so name+order matching is exact.
  struct ToolRowLive {
    std::shared_ptr<Label> dot;
    std::string name;
    bool resolved = false;
    std::shared_ptr<Widget> row;  // the compound [dot][body] row — the part key
                                  // for the mbuf re-render when the dot recolors
  };
  std::vector<ToolRowLive> liveToolRows;

  // Click-to-expand tool results: each ↳ body keeps its payload so the
  // click handler can repaint collapsed (3-line fold) or expanded (full).
  struct ExpandableResult {
    std::shared_ptr<Horizontal> row;
    std::shared_ptr<Paragraph> body;
    agent::AgentEvent ev;
    bool expanded = false;
    int gutterWidth = 2;  // row's gutter cells (toggle refits body against it)
  };
  std::vector<ExpandableResult> expandableResults;

  // ---- tool marquee + result formatting (claudex per-tool style) ---------
  // Args arrive as compact JSON; reduce to the ONE identifying field per
  // tool (shell → command line, read/write/edit → path, glob/grep →
  // pattern, …). Unknown tools / unparseable args (truncated write_file
  // blobs) fall back to a single-line capped dump.
  auto toolArgMarquee = [](const std::string& name,
                           const std::string& argsJson) {
    auto oneLine = [](std::string s, size_t cap) {
      for (auto& ch : s)
        if (ch == '\n') ch = ' ';
      return s.size() > cap ? s.substr(0, cap) + "…" : s;
    };
    Json::Value a;
    {
      Json::CharReaderBuilder rb;
      std::istringstream is(argsJson);
      std::string errs;
      if (!Json::parseFromStream(rb, is, &a, nullptr)) {
        return oneLine(argsJson, 100);
      }
    }
    if (name == "shell") {
      std::string cmd = a.get("bin", "").asString();
      if (a.isMember("args") && a["args"].isArray())
        for (const auto& av : a["args"]) cmd += " " + av.asString();
      return oneLine(cmd, 100);
    }
    if (name == "read_file" || name == "write_file" || name == "edit_file") {
      std::string s = a.get("path", "").asString();
      if (name == "write_file" && a.isMember("content"))
        s += " (" + std::to_string(a["content"].asString().size()) + " bytes)";
      if (name == "edit_file") {
        s += " (" + std::to_string(a.isMember("edits") &&
                                           a["edits"].isArray()
                                       ? a["edits"].size()
                                       : 1) +
             " edit(s))";
      }
      return s;
    }
    if (name == "glob" || name == "grep")
      return oneLine(a.get("pattern", "").asString(), 100);
    if (name == "web_search")
      return oneLine(a.get("query", "").asString(), 100);
    if (name == "remember")
      return oneLine(a.get("key", "").asString(), 60);
    if (name == "ask_user")
      return oneLine(a.get("question", "").asString(), 100);
    if (name == "think" || name == "todo") return std::string();
    // Unknown tool: compact single-line dump.
    return oneLine(argsJson, 100);
  };

  // Result preview: shell-shaped JSONs render stdout-first with an exit
  // marker; every other tool gets its first 3 lines as-is. Long lines are
  // hard-capped so a minified JSON blob can't flatten the transcript.
  auto toolResultPreview = [](const agent::AgentEvent& ev) {
    const size_t kLines = 3;
    const size_t kLineCap = 200;
    std::string body = ev.toolResult;
    std::string note;
    bool err = ev.isError;
    Json::Value r;
    bool parsed = false;
    {
      Json::CharReaderBuilder rb;
      std::istringstream is(ev.toolResult);
      if (Json::parseFromStream(rb, is, &r, nullptr)) parsed = r.isObject();
    }
    if (parsed && r.isMember("stdout")) {
      // shell shape: {exit_code, stdout, stderr, ...}
      long long exitCode = r.get("exit_code", 0).asInt64();
      if (exitCode != 0) err = true;
      std::string out = r.get("stdout", "").asString();
      std::string serr = r.get("stderr", "").asString();
      body = out.empty() ? std::string() : out;
      while (!body.empty() && body.back() == '\n') body.pop_back();
      if (!serr.empty()) {
        std::string flat = serr;
        for (auto& ch : flat)
          if (ch == '\n') ch = ' ';
        if (flat.size() > 120) flat = flat.substr(0, 120) + "…";
        note = "stderr: " + flat;
      }
      if (exitCode != 0)
        note = "exit " + std::to_string(exitCode) +
               (note.empty() ? "" : " · " + note);
    }
    std::vector<std::string> lines;
    std::istringstream is(body);
    std::string ln;
    while (std::getline(is, ln)) lines.push_back(ln);
    std::string preview;
    size_t shown = 0;
    for (; shown < lines.size() && shown < kLines; ++shown) {
      if (shown) preview += "\n";
      preview += lines[shown].size() > kLineCap
                     ? lines[shown].substr(0, kLineCap) + "…"
                     : lines[shown];
    }
    int hidden = (int)lines.size() - (int)shown + ev.resultMoreLines;
    if (body.empty() && !note.empty()) {
      preview = note;
      note.clear();
    }
    return std::tuple<std::string, int, std::string, bool>{preview, hidden,
                                                           note, err};
  };

  // Compact token counter display ("1.2K" for >=1000, plain otherwise).
  auto prettyCount = [](long long n) {
    if (n < 1000) return std::to_string(n);
    double k = n / 1000.0;
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1fK", k);
    std::string s = buf;
    auto dot = s.find('.');
    if (dot != std::string::npos && s.substr(dot) == ".0K")
      s = s.substr(0, dot) + "K";
    return s;
  };
  // opencode reasoning-summary split (context/thinking.ts): a leading
  // bolded title block "**Title**\n\n" is disclosure metadata styled in
  // the header; the rest is the markdown body.
  auto reasoningSummary = [](const std::string& text) {
    std::string content = text;
    // trim leading ws
    size_t b = content.find_first_not_of(" \t\r\n");
    if (b != std::string::npos) content = content.substr(b);
    std::string title;
    if (content.rfind("**", 0) == 0) {
      size_t close = content.find("**", 2);
      if (close != std::string::npos && close > 2) {
        std::string t = content.substr(2, close - 2);
        if (t.find_first_of("*\n") == std::string::npos) {
          size_t after = close + 2;
          // must be followed by blank line or end-of-text
          if (after >= content.size() ||
              content.compare(after, 2, "\n\n") == 0 ||
              content.substr(after).find_first_not_of(" \t\r\n") ==
                  std::string::npos) {
            title = t;
            size_t bodyStart = content.find("\n\n", after);
            content = bodyStart == std::string::npos
                          ? ""
                          : content.substr(bodyStart + 2);
          }
        }
      }
    }
    // trim trailing ws (trimEnd parity)
    size_t e = content.find_last_not_of(" \t\r\n");
    content = e == std::string::npos ? "" : content.substr(0, e + 1);
    return std::make_pair(title, content);
  };

  // opencode duration (util/locale.ts): 999ms -> "999ms", 61_000 ->
  // "1.0m"? no — "1m 1s". Exact thresholds below.
  auto opencodeDuration = [](float sec) {
    long long ms = (long long)(sec * 1000.0f);
    if (ms < 1000) return std::to_string(ms) + "ms";
    if (ms < 60000) {
      char buf[24];
      std::snprintf(buf, sizeof(buf), "%.1fs", ms / 1000.0);
      return std::string(buf);
    }
    if (ms < 3600000) {
      long long m = ms / 60000, r = (ms % 60000) / 1000;
      return std::to_string(m) + "m " + std::to_string(r) + "s";
    }
    long long h = ms / 3600000, r = (ms % 3600000) / 60000;
    return std::to_string(h) + "h " + std::to_string(r) + "m";
  };

  // Header line for the live/collapsed thinking block — opencode's
  // ReasoningHeader: streaming -> "Thinking"/"Thinking: <title>"; settled ->
  // "+ Thought: <title> · <duration>" (collapsed) or "- Thought: ..."
  // (expanded). One nexus deviation per user request: the LIVE header
  // carries a token gauge ("· 1.2K tok", bytes/4 estimate — the same
  // heuristic opencode/kimi use before usage data lands).
  // Parts: the animated icon (status-spinner braille frame) and the static
  // label. paintLiveBlocks styles them separately: icon = colored_bold
  // th.primary (same accent as the busy spinner), label = dim.
  auto buildThinkHeaderLive = [&](const std::string& title, long long tok,
                                  int frame) {
    std::string gauge = " · " + prettyCount(tok) + " tok";
    std::string icon = kBrailleFrames[frame % kBrailleN];
    std::string label = title.empty() ? "Thinking" + gauge
                                      : "Thinking: " + title + gauge;
    return std::make_pair(icon + " ", label);
  };
  auto buildThinkHeaderDone = [&](const std::string& title, float sec,
                                  bool open) {
    std::string out = open ? "∴ - Thought" : "∴ + Thought";
    std::string detail;
    if (!title.empty()) detail = title;
    std::string dur = opencodeDuration(sec);
    detail = detail.empty() ? dur : detail + " · " + dur;
    return detail.empty() ? out : out + ": " + detail;
  };

  // Finalize ("park") the live thinking block — opencode's
  // `reasoning-end`: the header settles to "∴ ± Thought: <title> · <dur>"
  // and the part keeps its POSITION and BODY (index.tsx:1633 renders the
  // body whenever the mode isn't hide). In show mode the parked block
  // keeps its full markdown body; in hide mode it folds to the header
  // line only. Called at turn end AND at tool boundaries — opencode's
  // part flow: reasoning that streams after a tool batch is a NEW part
  // rendering below the tool rows (think → act → think → act). The
  // reasoning buffer is CONSUMED here (cleared under the lock) and
  // thinkingPara reset, so the next ReasonChunk opens a FRESH block.
  // MessageBuffer incremental render state (2026-09-28, the 27% CPU
  // incident): per-delta + per-tick full-body markdown passes on a 300KB
  // reasoning stream burned the UI thread. Each CLOSED markdown block
  // (blank-line separated) renders EXACTLY ONCE into cached spans; only
  // the active tail block re-renders per paint. Reset at segment/turn
  // boundaries (collapseThinking).
  StyledText reasonSpansCache;
  std::string reasonRenderedUpTo;   // the exact body prefix already cached
  bool reasonClosedDirty = false;  // cache grew since last body set_styled
  // Live reasoning renders across THREE paragraphs (2026-10-10 CPU fix):
  // header (1 line, re-rendered per tick for the spinner — O(1)), closed
  // blocks (set_styled ONLY when a block closes — amortized, the wrap
  // cache survives between closes), active tail (per delta — O(block)).
  // The previous single-paragraph layout did set_styled(header+cache+
  // tail) per paint: the content-version bump re-wrapped the WHOLE
  // body every 250ms tick + every delta — O(n²) across the stream, the
  // operator's climbing-CPU report.
  std::shared_ptr<Paragraph> thinkHeaderPara;
  std::shared_ptr<Paragraph> thinkTailPara;
  auto collapseThinking = [&]() {
    if (!thinkingPara) return;
    // Phase 0: parks are the LEGAL shrink events (plan carve-out) — mark
    // them so height deltas at parks read as by-design in the trace.
    traceScroll("park: segment parks (legal shrink; body merges)");
    std::string rt;
    {
      std::lock_guard<std::mutex> lk(feed.m);
      rt = feed.reasoning;
      feed.reasoning.clear();
    }
    float sec = std::chrono::duration<float>(
                    std::chrono::steady_clock::now() - segmentStart)
                    .count();
    // opencode done-header: "+ Thought: <title> · <duration>" (collapsed)
    // / "- Thought: ..." (expanded). Title from the leading bold block;
    // duration via the locale formatter. No token count, no binding hint.
    const auto [title, body] = reasoningSummary(rt);
    const std::string summary =
        buildThinkHeaderDone(title, sec, showThinking);
    // Park: header settles; the body STAYS rendered in show mode (opencode
    // renders a finalized part's body whenever the mode isn't hide). Hide
    // mode folds to the header line only.
    StyledText st;
    // Header + body share ONE paragraph: the separator newline must ride
    // with the header span, exactly like the live paint's `header + "\n"`.
    // Without it the done-header and the first body line merge into one
    // row ("\u2202 - Thought: 1m 51sThe user is\u2026") at segment close.
    const std::string doneHdr =
        (showThinking && !body.empty()) ? summary + "\n" : summary;
    st.colored(doneHdr, theme.input_placeholder);
    if (showThinking && !body.empty())
      nexus::appendSpans(st, nexus::renderMarkdown(body, miniTheme(),
                                      theme.input_placeholder,
                                      &theme.background, 0.6));
    // The live trio merges into the settled single para; the aux paras
    // (header + active tail) hide — layout skips invisible children.
    thinkingPara->set_styled(st);
    // The parked block is NEVER empty (summary always carries the
    // "∴ ± Thought" line) — force visible. The creation-time
    // visible=false would otherwise swallow the parked header AND body
    // at settle: the whole block vanished from the transcript.
    thinkingPara->visible = true;
    // Parked para line 0 = the "∴ ± Thought" HEADER: indent resets to
    // flush (the live header's position) while the body's hard lines
    // keep the uniform 2-cell indent. The wrap cache keys on the
    // indent, so this re-wraps rather than shifting paint.
    thinkingPara->first_line_indent = 0;
    fitPara(thinkingPara);
    // Buffer path: the settled header+body must re-render through the
    // part (without this the ∴ ± Thought row never painted — the
    // live-session "no thinking header" report, 2026-10-16).
    transcript->mbufMarkDirty(thinkingPara);
    if (thinkHeaderPara) { thinkHeaderPara->visible = false; thinkHeaderPara.reset(); }
    if (thinkTailPara) { thinkTailPara->visible = false; thinkTailPara.reset(); }
    collapsedThink.push_back({thinkingPara, rt, summary});
    thinkingPara.reset();
    // Segment closed: the live-render cache is for the LIVE block only.
    reasonSpansCache = StyledText();
    reasonRenderedUpTo.clear();
    // Next segment (post-tool reasoning) counts from NOW.
    segmentStart = std::chrono::steady_clock::now();
  };

  // Result-body renderer, shared by the initial collapsed paint
// and the click-to-expand toggle. MUST live at main scope: the
// click lambda captures it by reference and fires long after
// renderToolEvent returned (the pre-fix local capture dangled).
  auto buildResultBody =
      [&](const agent::AgentEvent& e, bool expanded) -> StyledText {
    const auto [pv, hid, nt, err] = toolResultPreview(e);
    StyledText st;
    std::string expandedText = e.toolResult;
    if (expanded) {
      // Shell-shaped results: expanded shows the PARSED stdout, not the raw
      // JSON envelope (the collapsed preview parses; the expanded state must
      // not regress to {"exit_code":0,...} soup).
      Json::Value r;
      Json::CharReaderBuilder rb;
      std::istringstream is(e.toolResult);
      if (Json::parseFromStream(rb, is, &r, nullptr) && r.isObject() &&
          r.isMember("stdout")) {
        std::string out = r.get("stdout", "").asString();
        while (!out.empty() && out.back() == '\n') out.pop_back();
        expandedText = out;
      }
    }
    const std::string& text = expanded ? expandedText : pv;
    const std::string& note2 = expanded ? std::string() : nt;
    const int hidden2 = expanded ? 0 : hid;
    const bool isDiff = e.toolName == "edit_file" && !err &&
                        text.find('\n') != std::string::npos;
    const Color bodyC = err ? theme.error : theme.secondary;
    if (text.empty() && note2.empty())
      st.colored(err ? "(error)" : "(no output)",
                 theme.input_placeholder);
    if (!text.empty()) {
      if (isDiff) {
        // First line is the "Edited path (N replaced)" summary; the
        // rest are diff lines → MiniHighlight's diff role colors.
        const size_t nl = text.find('\n');
        st.colored(text.substr(0, nl), bodyC);
        st.colored("\n", bodyC);
        nexus::appendSpans(st,
                           nexus::highlightCode(text.substr(nl + 1), "diff",
                                               miniTheme(), nullptr, 1.0));
      } else {
        st.colored(text, bodyC);
      }
    }
    if (!note2.empty())
      st.colored(std::string(text.empty() ? "" : "\n  ") + note2,
                 err ? theme.error : theme.input_placeholder);
    if (hidden2 > 0)
      st.colored("\n  … +" + std::to_string(hidden2) +
                     " more lines (click to expand)",
                 theme.input_placeholder);
    else if (expanded)
      st.colored("\n  (click to collapse)", theme.input_placeholder);
    return st;
  };

  // Expand/collapse a tool-result row (shared by the click handler and
  // the Ctrl+O key binding — Claude Code's binding; on touchscreens the
  // keyboard path is the reliable one).
  auto toggleResult = [&](size_t idx) {
    if (idx >= expandableResults.size()) return;
    auto& r = expandableResults[idx];
    r.expanded = !r.expanded;
    r.body->set_styled(buildResultBody(r.ev, r.expanded));
    fitPara(r.body, transcript->width - r.gutterWidth);
    if (r.row) r.row->fixed_height = r.body->fixed_height;
    // MBUF: the compound row IS the result part's engine — the toggled
    // body must re-render through it (markDirty; the render loop wraps).
    if (transcript->mbuf_on_ && r.row) {
      transcript->mbuf_.part(transcript->mbufPartOf(r.row)).markDirty();
    }
    // (1) Anchor the toggled row: an expanded 40-line block pushes its
    // "(click to collapse)" hint past the fold when the tail pin shows
    // the transcript's end — open blocks from their TOP instead
    // ("click to collapse not appearing").
    const auto& kids = transcript->get_children();
    int rowTop = 0;
    for (const auto& ch : kids) {
      if (ch == r.row) break;
      rowTop += ch->fixed_height > 0 ? ch->fixed_height : ch->height;
    }
    // content_height is only recomputed at layout() time, so it is STALE
    // here (still the pre-toggle value). Clamping against the stale value
    // let a COLLAPSE land past the new content end — the viewport showed
    // blank rows below the last line (“scrolled to empty bottom”). Sum the
    // children fresh instead: r.row->fixed_height was updated above, so
    // this is the post-toggle content height.
    int content = 0;
    for (const auto& ch : kids)
      content += ch->fixed_height > 0 ? ch->fixed_height : ch->height;
    int maxScroll = std::max(0, content - transcript->height);
    transcript->scroll_offset = std::min(rowTop, maxScroll);
    followTail = false;  // deliberate anchor; submit re-arms follow
    // (2) The Input is the app's ONLY keyboard consumer; the global
    // click-to-focus walk can hand focus to chrome widgets (sidebar,
    // status row), after which typed text vanishes. Re-focus after
    // every toggle ("input line not consistently getting focus").
    input->set_focus(true);
  };

  // Render a structured tool event into transcript rows (claudex tool style):
  //   start  → "● name(args-preview)"   — dim dot (pending)
  //   end    → matching row's dot turns green (red on error), plus the
  //            child result row "  ↳  <first 3 lines> … +N more lines"
  auto renderToolEvent = [&](const agent::AgentEvent& ev) {
    if (ev.type == agent::AgentEvent::ToolCallStart) {
      // opencode part flow: reasoning ends BEFORE the tool call runs
      // (processor.ts: reasoning-end → tool-call). Park the live segment
      // — the body stays rendered in show mode, the header settles —
      // then tool rows append BELOW it and post-tool reasoning opens a
      // FRESH block below those (think → act → think → act). No-op when
      // no thinking block is live (collapseThinking early-returns).
      collapseThinking();
      // ROUND BOUNDARY: clear the streamed-envelope buffer. THE
      // duplicate-reply root cause (live-proven 2026-10-12): feed.content
      // accumulated across rounds, liveReplyText() anchors the FIRST
      // message in the buffer, so every later round's fresh live row
      // re-extracted and repainted round-1's message verbatim (the log
      // showed the text in ONE envelope only — our accumulation, not a
      // model re-emit). Each round's stream must anchor its OWN envelope.
      {
        std::lock_guard<std::mutex> lk(feed.m);
        feed.content.clear();
      }
      // SETTLE the live reply row: its streamed content is final for
      // this envelope (already processed by the operator). Consumed +
      // handle-dropped so the turn's FINAL ReplyChunk never overwrites
      // it and the NEXT envelope's stream opens a FRESH row — the settled
      // row stays painted where it streamed (above the tool rows).
       if (liveReplyPara) {
         liveConsumed = true;
         replyParkArmed = true;  // fresh round: re-arm the once-per-reply park
         traceScroll("park: armed (round boundary)");
         liveReplyPara.reset();
         liveReplyRow.reset();
       }
      StyledText st;
      st.bold(ev.toolName);
      const std::string marquee = toolArgMarquee(ev.toolName, ev.toolArg);
      if (!marquee.empty())
        st.colored("(" + marquee + ")", theme.secondary);
      auto gr = addGutterRow("● ", theme.secondary, st);
      liveToolRows.push_back({gr.gutter, ev.toolName, false, gr.row});
    } else if (ev.type == agent::AgentEvent::ToolCallEnd) {
      // Resolve the matching start row (FIFO by name: the tool loop is
      // strictly sequential on the worker thread).
      auto [preview, hidden, note, isErr] = toolResultPreview(ev);
      bool matched = false;
      for (auto& tr : liveToolRows) {
        if (tr.resolved || tr.name != ev.toolName) continue;
        tr.resolved = true;
        tr.dot->fg_color = isErr ? theme.error : theme.success;
        // Buffer path: the dot recolor is a WIDGET mutation — the row's
        // part must re-render or the cached cells keep the pending color
        // forever (the operator's "dots never turn green/red" report:
        // the stock walk repainted this for free; parts need the mark).
        transcript->mbufMarkDirty(tr.row);
        matched = true;
        break;
      }
      // Result body renderer, shared by the initial collapsed paint and
      // the click-to-expand toggle. Collapsed: 3-line fold + "… +N (click
      // to expand)". Expanded: the full payload (bounded by the engine's
      // preview cap) + "(click to collapse)". edit_file diffs color
      // through MiniHighlight's diff roles in BOTH states.
      if (matched || !liveToolRows.empty()) {
        // Normal case: hang under its call row via the ↳ gutter, with a
        // CLICKABLE body that toggles collapsed/expanded.
        auto gr = addGutterRow("  ↳  ", theme.input_placeholder,
                               buildResultBody(ev, false),
                               /*clickableBody=*/true, /*blockGap=*/false);
        expandableResults.push_back({gr.row, gr.body, ev, false,
                                     gr.gutter->fixed_width});
        const size_t idx = expandableResults.size() - 1;
        std::static_pointer_cast<ClickableParagraph>(gr.body)->on_activate =
            [&, idx]() { toggleResult(idx); };
      } else {
        // Orphan finish (start event missed, e.g. mid-turn collapse): show
        // the result with the tool name so it isn't free-floating.
        StyledText named;
        named.bold(ev.toolName).add(": ");
        named.colored(preview, isErr ? theme.error : theme.secondary);
        addGutterRow("● ", isErr ? theme.error : theme.success, named);
      }
    }
  };


  // === Event-driven painting (nexustui-native) ===============================
  // The docs' model: worker events arrive via App::post, the loop drains
  // ALL queued callbacks and paints ONCE — coalescing is the framework's
  // job. There is NO content flush timer. The ONLY timer left is a 250ms
  // busy-tick that animates the spinner + the thinking-header's elapsed
  // seconds (the two things that move with no content arriving).



  // Paint the live blocks from the delta buffers. Runs ON THE UI THREAD via
  // App::post (one post per delta; the loop coalesces the REDRAWS — but it
  // still runs every queued callback). The app.post loop drains ALL queued
  // paints before one render: without a gate, a reasoning burst that queued
  // 50 posts runs 50 FULL renderMarkdown passes over the whole buffer —
  // O(n²) work per frame, the 30%-CPU stall/hang on expanded reasoning.
  // feed.dirty is set by the Reason/TextChunk sink and cleared by the LAST
  // paint below; a queued post that finds nothing new bails immediately.
  auto paintLiveBlocks = [&]() {
    {
      std::lock_guard<std::mutex> lk(feed.m);
      if (!feed.dirty) return;
    }
    // Focus chrome: dialogs unfocus the Input; keep the rails honest.
    {
      bool focused = input->has_focus();
      if (focused != lastFocused) {
        lastFocused = focused;
        reflectFocus();
      }
    }
    refitOnResize();
    // Re-derive followTail (wheel/trackpad set scroll_offset directly) and
    // re-pin the tail: ScrollableVertical never clamps scroll_offset.
    // Re-derive from the PIN TARGET: the user is "following" while within
    // one row of it — EXCEPT across a viewport-height change (soft-keyboard
    // pop/hide resizes the terminal ~15 rows): that moves the pin by OUR
    // geometry, not the user scrolling away, and the old logic killed the
    // follow on every keyboard pop ("not scrolling to bottom when we
    // type"). Height change → follow survives; re-pin at the new bottom.
    if (transcript->height > 0 && transcript->height != seenHeight) {
      seenHeight = transcript->height;
      // Keep whatever follow state the user had; re-pin below.
      traceScroll("derive: HEIGHT CHANGE height=" +
                  std::to_string(transcript->height) + " follow kept=" +
                  (followTail ? std::string("true") : std::string("false")));
    } else {
      // Phase 1: position-based re-derivation is DEAD while the sticky hold
      // is set (phone trace 20:39:39: stale offset re-armed follow at
      // target<=0 and the pin annihilated the user's position 193->0).
      // No hold: legacy tolerance behavior stands (bottom-adjacent = follow).
      if (!manualHold) {
        const bool derived =
            transcript->scroll_offset >= transcript->tailOffset() - 1;
        if (derived != followTail) {
          traceScroll("derive: follow " +
                      (followTail ? std::string("true") : std::string("false")) +
                      " -> " +
                      (derived ? std::string("true") : std::string("false")) +
                      " offset=" + std::to_string(transcript->scroll_offset) +
                      " target-1=" +
                      std::to_string(transcript->tailOffset() - 1) +
                      " (stale-offset re-arm shows here)");
        }
        followTail = derived;
      }
    }
    scrollTail();

    bool haveReasoning = false;
    std::string liveReply;
    {
      std::lock_guard<std::mutex> lk(feed.m);
      if (!feed.reasoning.empty()) haveReasoning = true;
      liveReply = liveReplyText(feed.content);
      feed.dirty = false;
    }
    if (haveReasoning) {
      if (!thinkingPara) {
        gapBeforeBlockRow();
        // The live trio: header (spinner line), closed blocks (amortized),
        // active tail (per delta). Contiguous paragraphs read as ONE
        // block visually.
        thinkHeaderPara = appendPara(StyledText());
        thinkingPara = appendPara(StyledText());
        thinkTailPara = appendPara(StyledText());
        // Empty body/tail paras are INVISIBLE until they hold content —
        // an eagerly-created empty paragraph paints a BLANK ROW inside
        // the reasoning block (start of stream, /thinking hide mode,
        // between block closes): the operator's visual-artifact report
        // on soft-kb resize repaints. Visible flips on at first content.
        thinkingPara->visible = false;
        thinkTailPara->visible = false;
        // Preserve whitespace in the reasoning body: models embed code
        // blocks (fenced, indented) in their thinking. Safe since the
        // vendored char-count span fix. UNIFORM BODY INDENT: the first
        // visual line indents 2 exactly like every continuation — a
        // flush first line read as a stray indent level (operator
        // report). The HEADER is its own para and stays flush.
        for (auto* p : {thinkingPara.get(), thinkTailPara.get()}) {
          p->preserve_whitespace = true;
          p->first_line_indent = 2;
          p->hanging_indent = 2;
        }
        reasonClosedDirty = false;
        // Body geometry from birth; the frame's 2-col pads carry the
        // edge margin structurally — no per-row subtractions.
        fitPara(thinkingPara);
      }
      const Color dimColor = theme.input_placeholder;
      size_t rlen = 0;
      std::string rt;
      {
        std::lock_guard<std::mutex> lk(feed.m);
        rlen = feed.reasoning.size();
        // opencode parity: expanded mode renders the FULL markdown body as
        // it streams (title split into the header). Perf rests on the
        // Paragraph wrap cache (paint-side) + the dirty gate; the markdown
        // pass per delta is the same cost opencode pays.
        if (showThinking) rt = feed.reasoning;
      }
      // opencode live header: "Thinking" / "Thinking: <title>" — the title
      // is the leading bold block of the FULL reasoning; probe just the
      // head (constant work), never the whole buffer. The HEAD PROBE feeds
      // the title; the BODY is split from the head probe too (the title
      // can only live in the head — everything past 256 bytes is body by
      // construction, O(1) per paint instead of reasoningSummary's O(n)
      // full-buffer trim + compare).
      std::string headProbe;
      {
        std::lock_guard<std::mutex> lk(feed.m);
        headProbe = feed.reasoning.substr(
            0, std::min<size_t>(feed.reasoning.size(), 256));
      }
      std::string liveTitle, liveBody;
      {
        // Constant-work title probe: reasoningSummary over the head only.
        // If a title exists it starts at byte 0 and closes within the head;
        // bodyStart is found in the head and the body = remainder of rt
        // past that offset (O(head) + one substr).
        const auto [t, b] = reasoningSummary(headProbe);
        liveTitle = t;
        if (!t.empty()) {
          // The title consumed head bytes; recompute bodyStart on rt.
          const size_t titleLen = 2 + t.size() + 2;  // ** + title + **
          const size_t bodyStart = rt.find("\n\n", titleLen);
          liveBody = bodyStart == std::string::npos
                         ? std::string()
                         : rt.substr(bodyStart + 2);
        } else {
          liveBody = rt;
        }
      }
      // --- The live trio paint (2026-10-10 CPU fix) ----------------------
      // header: O(1) per paint (spinner/tokens/seconds)
      // closed: set_styled ONLY when a block closed (wrap cache survives)
      // tail:   O(active block) per paint
      StyledText hdr;
      const auto [hdrIcon, hdrLabel] =
          buildThinkHeaderLive(liveTitle, (long long)rlen / 4, spinPos);
      hdr.colored_bold(hdrIcon, theme.primary);
      hdr.colored(hdrLabel, dimColor);
      if (thinkHeaderPara) {
        thinkHeaderPara->set_styled(hdr);
        fitPara(thinkHeaderPara);
        // Offscreen: the header mutates per paint (spinner/tokens) —
        // mark dirty or the offscreen shows it frozen.
        transcript->offscreenMarkDirty(thinkHeaderPara);
        // Buffer path: same — the live "∴ Thinking · N tok" header is
        // the ONLY visible streaming activity in hide-body mode
        // (default); unmarked it never painted at all.
        transcript->mbufMarkDirty(thinkHeaderPara);
      }
      if (showThinking && !liveBody.empty()) {
        // MessageBuffer model (qt-irc-test): invalidation is EVENT-DRIVEN
        // (collapseThinking / turn reset / toggleThinking clear the cache at
        // the event site) — never verified by re-comparing content per read.
        // The ONLY per-paint invariant: append-only streaming GROWS the
        // cached prefix; a SHRINK is the non-append signature (steer rewrite)
        // and rebuilds the cache from scratch.
        if (liveBody.size() < reasonRenderedUpTo.size()) {
          reasonSpansCache = StyledText();
          reasonRenderedUpTo.clear();
          reasonClosedDirty = true;
        }
        if ((std::size_t)liveBody.size() > reasonRenderedUpTo.size()) {
          const std::string tail =
              liveBody.substr(reasonRenderedUpTo.size());
          // Blocks close at the stream's NATURAL boundaries only (blank
          // lines) — the MessageBuffer's item boundaries. No synthetic
          // size-threshold cuts: a cut is not an item boundary and can split
          // a code fence/list mid-construct, breaking markdown state in both
          // halves (operator ruling: no cut-offs).
          const std::size_t cut = tail.rfind("\n\n");
          if (cut != std::string::npos && cut > 0) {
            // Close the finished block: render once, extend the cache.
            const std::string closed = tail.substr(0, cut + 2);
            nexus::appendSpans(reasonSpansCache,
                nexus::renderMarkdown(closed, miniTheme(),
                                      theme.input_placeholder,
                                      &theme.background, 0.6));
            reasonRenderedUpTo += closed;
            reasonClosedDirty = true;  // body para must re-set_styled
          }
        }
        // Closed blocks: ONLY on cache growth (amortized) — this is
        // the whole point; per-paint set_styled re-wrapped the full body.
        if (thinkingPara && reasonClosedDirty) {
          StyledText closedSt;
          nexus::appendSpans(closedSt, reasonSpansCache);
          thinkingPara->set_styled(closedSt);
          // Visible iff it holds content: the paras are created hidden
          // (no blank rows at stream start); a closed block just landed.
          const bool closedVis = !closedSt.empty();
          if (closedVis != thinkingPara->visible) {
            traceScroll("tail-para: closed-body visible " +
                        (closedVis ? std::string("true")
                                   : std::string("false")) +
                        " (content_height oscillation suspect)");
          }
          thinkingPara->visible = closedVis;
          fitPara(thinkingPara);
          // Step 2: the widget IS the engine — both paths feed it above;
          // the part just needs the re-render signal (the render loop's
          // formatAll wraps; the deleted branch re-wrapped per paint AND
          // re-built the shadow spans).
          if (transcript->mbuf_on_) {
            transcript->mbuf_.part(transcript->mbufPartOf(thinkingPara))
                .markDirty();
          } else {
            transcript->offscreenMarkDirty(thinkingPara);
          }
          reasonClosedDirty = false;
        }
        // Active tail (open block) renders fresh each paint — small.
        if (thinkTailPara) {
          StyledText tailSt;
          if (liveBody.size() > reasonRenderedUpTo.size())
            nexus::appendSpans(tailSt,
                nexus::renderMarkdown(liveBody.substr(reasonRenderedUpTo.size()),
                                      miniTheme(), theme.input_placeholder,
                                      &theme.background, 0.6));
          thinkTailPara->set_styled(tailSt);
          // Same rule: empty tail == hidden (the blank-row artifact the
          // creation-time visible=false guards against), content shows.
          const bool tailVis = !tailSt.empty();
          if (tailVis != thinkTailPara->visible) {
            traceScroll("tail-para: active-tail visible " +
                        (tailVis ? std::string("true")
                                 : std::string("false")) +
                        " (Issue 2: hide-on-block-close oscillation)");
          }
          thinkTailPara->visible = tailVis;
          // Tail IS active body: identical geometry to the closed blocks.
          fitPara(thinkTailPara);
          if (transcript->mbuf_on_) {
            transcript->mbuf_.part(transcript->mbufPartOf(thinkTailPara))
                .markDirty();
          } else {
            transcript->offscreenMarkDirty(thinkTailPara);
          }
        }
      }
    }
    if (!liveReply.empty()) {
      // Operator rule (2026-10-12): NOTHING renders beneath an ACTIVE
      // thinking block — but the park fires ONCE PER REPLY ROW, not per
      // content delta: GLM interleaves reasoning/content at the delta
      // level and a per-delta park fragmented rounds into one ∴ header
      // per word (the 16-micro-block session). After the first park,
      // later reasoning bursts merge into ONE live segment below the
      // reply; the next round boundary (tool/turn settle) parks it.
      if (thinkHeaderPara && replyParkArmed) {
        traceScroll("park: content-arrival park fires (reply row below)");
        collapseThinking();
        replyParkArmed = false;
      }
      if (!liveReplyPara) {
        // Live reply stream paints inside a "● " gutter row; only the body
        // paragraph updates per delta. Markdown roles render live too —
        // partial text degrades gracefully (unparsed fences stay plain).
        auto gr = addGutterRow("● ", theme.foreground, StyledText());
        liveReplyRow = gr.row;
        liveReplyPara = gr.body;
        // Fresh envelope -> fresh live row: it re-earns overwrite rights.
        // The ToolCallStart settlement consumed the PREVIOUS row; without
        // this reset every round-2+ ReplyChunk took the addAgentRow path
        // and double-rendered each envelope's text (live row + emit row).
        liveConsumed = false;
      }
      StyledText liveBody;
      nexus::appendSpans(liveBody, nexus::renderMarkdown(liveReply, miniTheme(),
                                              theme.foreground, nullptr, 1.0));
      liveReplyPara->set_styled(liveBody);
      // Measure at the PAINT width: the body lives in a "● " gutter row
      // (layout gives it width-2). The old full-width measure undercounted
      // wrapped lines and the render's `line_idx < height` clipped the
      // reply tail — the "-2" removed by the 2026-10-10 even-margins
      // change was (unknowingly) compensating for exactly this gutter.
      fitPara(liveReplyPara, transcript->width - 2);
      if (liveReplyRow) liveReplyRow->fixed_height = liveReplyPara->fixed_height;
      // Step 2: the compound row IS the reply part's engine — the body
      // child carries the content (fed above); the part just needs the
      // re-render signal. The deleted branch rebuilt the shadow spans
      // (glyph + full body) per delta — O(n) stores for a dead copy.
      if (transcript->mbuf_on_ && liveReplyRow) {
        transcript->mbuf_.part(transcript->mbufPartOf(liveReplyRow))
            .markDirty();
      } else {
        // Offscreen: the live reply body mutates per delta — mark the ROW
        // (the gutter Horizontal is the offscreen-tracked widget).
        transcript->offscreenMarkDirty(liveReplyRow);
      }
    }
  };

  // Busy-tick: the only timer. Animates the spinner + refreshes the thinking
  // header's elapsed seconds between deltas. App::run marks needs_render
  // after every timer callback — no explicit app.update() needed here.
  //
  // MessageBuffer once-per-change contract (qt-irc-test): the tick is a
  // HEADER-ONLY event — it must NOT set feed.dirty (that forces the FULL
  // paint pass: closed-block rebuild + O(open-block) tail renderMarkdown,
  // 4x/sec with ZERO new bytes — the live expanded-reasoning CPU climb,
  // 7%->10%). Instead the tick repaints ONLY the header paragraph (spinner
  // frame, token gauge, elapsed seconds — all O(1)); body/tail paragraphs
  // render only when a delta actually arrived (the ReasonChunk path sets
  // feed.dirty, the delta-triggered paint consumes it).
  auto uiTick = [&]() {
    refitOnResize();
    if (busyNow.load()) {
      setStatus(true, /*tickSpinner=*/true);
      if (thinkHeaderPara) {
        // O(1) header repaint ONLY: spin frame + token gauge + seconds.
        // The header reads the CURRENT token count under the feed lock but
        // never marks the feed dirty — no body work, no tail re-render.
        size_t rlen = 0;
        std::string headProbe;
        {
          std::lock_guard<std::mutex> lk(feed.m);
          rlen = feed.reasoning.size();
          headProbe = feed.reasoning.substr(
              0, std::min<size_t>(feed.reasoning.size(), 256));
        }
        const Color dimColor = theme.input_placeholder;
        StyledText hdr;
        const auto [liveTitle, discardBody] = reasoningSummary(headProbe);
        const auto [hdrIcon, hdrLabel] =
            buildThinkHeaderLive(liveTitle, (long long)rlen / 4, spinPos);
        hdr.colored_bold(hdrIcon, theme.primary);
        hdr.colored(hdrLabel, dimColor);
        thinkHeaderPara->set_styled(hdr);
        fitPara(thinkHeaderPara);
        transcript->offscreenMarkDirty(thinkHeaderPara);
        transcript->mbufMarkDirty(thinkHeaderPara);
        // No feed.dirty = true. No paintLiveBlocks(). Body/tail repaint
        // stays delta-driven (once per CHANGE, the model's contract).
      }
    } else {
      // (timer opt-out was inert in the fork — not re-applied; see the
      // vendored README's dropped-set)
    }
  };
  TimerId tickTimer{};
  std::atomic<bool> tickAlive{false};
  auto startTick = [&]() {
    if (tickAlive.exchange(true)) return;  // already armed
    tickTimer = app.add_timer(250, uiTick);
  };
  auto stopTick = [&]() {
    if (!tickAlive.exchange(false)) return;
    app.remove_timer(tickTimer);
  };

  // --- agent event wiring -----------------------------------------------------
  agent.setEventSink([&](const agent::AgentEvent& ev) {
    switch (ev.type) {
      case agent::AgentEvent::ReasonChunk:
      case agent::AgentEvent::TextChunk: {
        // nexustui-native painting: fold the delta under the lock, post ONE
        // paint pass; the loop drains queued posts and redraws once. No
        // timer, no polling, no dedup caches (docs/core-concepts.md).
        std::lock_guard<std::mutex> lk(feed.m);
        if (ev.type == agent::AgentEvent::ReasonChunk) {
          feed.reasoning += ev.text;
        } else {
          feed.content += ev.text;
          // O(new bytes) per delta — the accumulation is per-ROUND now
          // (the ToolCallStart boundary clears it), so no re-extraction
          // of earlier rounds' envelopes is possible.
        }
        feed.dirty = true;
        app.post([&paintLiveBlocks]() { paintLiveBlocks(); });
        return;
      }
      default:
        break;
    }
    app.post([&app, &appendLine, &setStatus, &feed, &thinkingPara,
              &thinkHeaderPara, &thinkTailPara,
              &liveReplyPara, &liveReplyRow, &liveConsumed, &replyParkArmed, &turnStart, &segmentStart,
              &reasonSpansCache, &reasonRenderedUpTo, &reasonClosedDirty, &rearmFollow,
              &fitPara, &theme, &transcript,
              &busyNow, &agent, &input, &cfg, &pendingAsk, &prettyCount,
              &collapsedThink, &showThinking, &startTick, &stopTick,
              &queuedPrompts, &renderToolEvent, &addAgentRow, &liveToolRows,
              &collapseThinking, &miniTheme,
              &reflectFocus, &lastFocused,
              ev]() {
      switch (ev.type) {
        case agent::AgentEvent::ReplyChunk: {
          if (!liveConsumed && liveReplyPara) {
            // The live-streamed row already painted; the first final chunk
            // overwrites its body (accurate final text), the rest append as
            // new "● " rows. This gives unbroken stream→final.
            StyledText finalBody;
            nexus::appendSpans(finalBody,
                        nexus::renderMarkdown(ev.text, miniTheme(),
                                    theme.foreground, nullptr, 1.0));
            liveReplyPara->set_styled(finalBody);
            // Measure at the row the PAINT uses: the reply body lives in
            // a "● " gutter row — the layout gives it width-2 while the
            // old full-width measure UNDERCOUNTED wrapped lines and the
            // render's `line_idx < height` clipped the reply tail
            // (operator: "we only saw to '+ NAVIGATOR'" — log had the
            // full envelope).
            fitPara(liveReplyPara, transcript->width - 2);
            if (liveReplyRow)
              liveReplyRow->fixed_height = liveReplyPara->fixed_height;
            transcript->offscreenMarkDirty(liveReplyRow);
            // Buffer path: the settled final text must overwrite the
            // streamed body through the part (else the row keeps the
            // last streamed paint, missing the envelope's final text).
            transcript->mbufMarkDirty(liveReplyRow);
            liveConsumed = true;
          } else {
            addAgentRow(ev.text);
          }
          break;
        }
        case agent::AgentEvent::Error:
          appendLine("!error", ev.text);
          break;
        case agent::AgentEvent::Info:
          // Event-driven order: the thinking header paints on the FIRST
          // reasoning delta (posted), so by the time any tool/Info row
          // arrives the header already sits above — no deferral queue.
          appendLine("·info", ev.text);
          break;
        case agent::AgentEvent::ToolCallStart:
        case agent::AgentEvent::ToolCallEnd:
          renderToolEvent(ev);
          break;
        case agent::AgentEvent::ModelsFetched: {
          std::istringstream ss(ev.text);
          std::string line;
          std::vector<std::string> modelIds;
          while (std::getline(ss, line)) {
            if (!line.empty()) modelIds.push_back(line);
          }
          if (modelIds.empty()) {
            appendLine("!error", "no models reported by provider");
            break;
          }

          auto dlg = std::make_shared<PickerDialog>(&app);
          dlg->set_title(" pick a model: Up/Down, Enter selects, Esc closes ");
          std::weak_ptr<PickerDialog> dlg_weak = dlg;
          auto list = std::make_shared<ScrollableVertical>();

          for (const std::string& id : modelIds) {
            auto btn = std::make_shared<Button>(id);
            btn->fixed_height = 1;
            auto pick = [id, dlg_weak, &app, &cfg, &agent, &appendLine,
                         &setStatus, &busyNow, &pendingAsk]() {
              agent.setModel(id);
              cfg.llama.model = id;
              appendLine("·cmd", "model set to " + id);
              setStatus(busyNow.load(), /*tickSpinner=*/false);
              if (auto d = dlg_weak.lock()) d->dismiss();
            };
            btn->set_on_click(pick);
            dlg->rows.push_back(btn);
            dlg->actions.push_back(pick);
            list->add(btn);
          }
          dlg->add(list);
          dlg->list = list;

          // Fit to terminal: capped so the picker never extends past the
          // visible screen. NOTE: Dialog does NOT map fixed_width/fixed_height
          // to width/height itself (MenuDialog does it in its show()); the
          // plain Dialog renders at 0x0 unless we set width/height directly.
          auto sz = Terminal::getSize();
          dlg->fixed_height = std::min((int)modelIds.size() + 2,
                                       std::max(4, sz.second - 6));
          dlg->fixed_width = std::min(72, sz.first - 4);
          dlg->height = std::max(4, dlg->fixed_height);
          dlg->width = std::max(20, dlg->fixed_width);
          dlg->open();
          dlg->select(0);  // after open() so list height is real

          // nexustui's App dispatches keys to its focused widget BEFORE dialogs,
          // and Input::on_event swallows every key it sees. Input only eats
          // keys while has_focus(), so: unfocus it while the picker is up,
          // restore when the picker closes.
          input->set_focus(false);
          dlg->on_close = [&input, &lastFocused, &reflectFocus]() {
            input->set_focus(true);
            lastFocused = true;
            reflectFocus();
          };
          appendLine("·cmd", "Showing " + std::to_string(modelIds.size()) +
                                 " model");

          break;
        }
        case agent::AgentEvent::AskQuestion: {
          // Inline prompt: show the question and park input — the next Enter
          // is routed to the agent as the answer instead of a new prompt.
          appendLine("·cmd", "AGENT ASKS: " + ev.text);
          appendLine("·cmd", "your next message answers it; empty line passes");
          pendingAsk.store(true);
          // Also park the model-visible status (spinner does "thinking").
          setStatus(true, /*tickSpinner=*/false);
          break;
        }
        case agent::AgentEvent::BusyChanged: {
          bool nowBusy = ev.text == "1";
          busyNow.store(nowBusy);
          setStatus(nowBusy, /*tickSpinner=*/false);
          if (nowBusy) {
            // TURN START is an explicit re-arm (Phase 1): the operator
            // submitted something — "take me to the new turn".
            rearmFollow();
            // Arm the busy-tick (spinner + thinking-header seconds).
            startTick();
            // New turn: reset live state.
            std::lock_guard<std::mutex> lk(feed.m);
            feed.reasoning.clear();
            feed.content.clear();
            feed.dirty = false;
            thinkingPara.reset();
            if (thinkHeaderPara) { thinkHeaderPara->visible = false; thinkHeaderPara.reset(); }
            if (thinkTailPara) { thinkTailPara->visible = false; thinkTailPara.reset(); }
            liveReplyPara.reset();
            liveReplyRow.reset();
            liveToolRows.clear();
            liveConsumed = false;
            replyParkArmed = true;  // new turn: re-arm the once-per-reply park
            reasonSpansCache = StyledText();
            reasonRenderedUpTo.clear();
            turnStart = std::chrono::steady_clock::now();
            segmentStart = turnStart;
          } else {
            // Turn complete: collapse the final reasoning segment (same
            // helper the tool-boundary path uses).
            collapseThinking();
            // Turn finished → disarm the busy-tick.
            stopTick();
            // Dispatch the oldest queued prompt (if any): kimi's turn-ended
            // drain. The queue head was already painted as a "you" row when
            // it was queued — don't repaint it now.
            if (!queuedPrompts.empty()) {
              const std::string next = queuedPrompts.front();
              queuedPrompts.pop_front();
              agent.submit(next);
            }
          }
          break;
        }
        default:
          break;
      }
    });
  });

  // Enter submits (Input has no built-in submit callback; a global binding
  // keeps chat behavior uniform regardless of focus). Raw mode delivers CR.
  // Slash-command dispatch table (P1). One entry per command; handlers
  // receive the argument text after "<name> " ("" when the command was typed
  // bare). /help is GENERATED from this table so the help text can never
  // drift from behavior. Matching: exact name/alias, or name/alias followed
  // by a space (the rest of the line becomes the argument).
  struct SlashCommand {
    std::string name;    // e.g. "/model"
    std::string alias;   // optional second name, "" when none
    std::string usage;   // shown by /help
    std::function<void(const std::string&)> run;
  };
  // Toggle "show thinking" (Ctrl+T): delegates to a parallel lambda that
  // redoes the same paragraphs — call it so we land on a consistent state.
  auto toggleThinking = [&]() {
    showThinking = !showThinking;
    for (auto& blk : collapsedThink) {
      if (!blk.para) continue;
      // opencode disclosure marker: "+ Thought: …" collapsed, "- Thought:
      // …" expanded. Rebuild the parked header line with the flipped
      // marker; the body renders below it when open.
      StyledText st;
      {
        // "∴" is 3 UTF-8 bytes; the disclosure marker is the byte at
        // index 4 ('+' collapsed / '-' expanded) — flip just that byte.
        std::string hdr = blk.summary;
        if (hdr.size() > 4 && hdr[0] == (char)0xE2) {
          hdr[4] = showThinking ? '-' : '+';
        }
        blk.summary = hdr;
        // Same one-paragraph contract as the live paint: the separator
        // newline rides with the header span when the body renders below.
        st.colored(showThinking ? hdr + "\n" : hdr,
                   theme.input_placeholder);
      }
      if (showThinking) {
        // Expanded: subtle markdown (0.6-alpha mix toward the background —
        // opencode's thinkingOpacity). No italics anywhere.
        nexus::appendSpans(st, nexus::renderMarkdown(blk.full, miniTheme(),
                                       theme.input_placeholder,
                                       &theme.background, 0.6));
      } else {
        // Collapsed: header only.
      }
      blk.para->set_styled(st);
      fitPara(blk.para);
      transcript->offscreenMarkDirty(blk.para);
      transcript->mbufMarkDirty(blk.para);
    }
    // Scroll discipline (mirror of the tool-row toggle, ~L1320):
    // content_height is stale until the next layout, and pinTail()
    // reads it — a COLLAPSE shrinks the content while scroll_offset
    // still points into the pre-shrink tail, so the viewport strands
    // in the blank region past the new content end ("scrolled to
    // empty bottom": everything vanishes, resize can't save it while
    // the stale pin keeps re-arming). Clamp against the fresh child
    // sum; the layout-time pin then lands inside real content.
    {
      const auto& kids = transcript->get_children();
      int content = 0;
      for (const auto& ch : kids)
        content += ch->fixed_height > 0 ? ch->fixed_height : ch->height;
      const int maxScroll = std::max(0, content - transcript->height);
      if (transcript->scroll_offset > maxScroll)
        transcript->scroll_offset = maxScroll;
    }
    // The LIVE segment follows the new mode immediately (header-only vs
    // header+tail) instead of waiting for the next reasoning delta. Mark
    // dirty: the paint gate bails on a clean feed (no queued delta).
    // Scope the lock to the flag ONLY — paintLiveBlocks re-locks feed.m
    // (dirty check + buffer read), so holding it across the call is a
    // self-deadlock on the UI thread that also wedges the worker's next
    // ReasonChunk in the event sink (both threads queue on feed.m forever).
    if (thinkHeaderPara) {
      {
        std::lock_guard<std::mutex> lk(feed.m);
        feed.dirty = true;
      }
      if (!showThinking) {
        // HIDE mid-stream: clear the live body paras NOW. Without this
        // the last show-mode paint lingers as a frozen block (hide mode
        // paints no body, so nothing ever replaces it). Hidden paras
        // are skipped by the layout — no blank rows; the show-mode paint
        // re-arms visible on the next delta. (The first attempt at this
        // fix "failed" only because the keystroke starved behind the
        // wake-pipe flood — fixed in the vendored readRawEvent.)
        if (thinkTailPara) {
          thinkTailPara->set_styled(StyledText());
          thinkTailPara->visible = false;
          transcript->offscreenMarkDirty(thinkTailPara);
        }
        if (thinkingPara) {
          thinkingPara->set_styled(StyledText());
          thinkingPara->visible = false;
          transcript->offscreenMarkDirty(thinkingPara);
        }
        // Reset the render cache: re-expanding mid-stream rebuilds the
        // closed blocks from the full liveBody (one-time O(body) pass
        // on a user-triggered event — the per-delta contract resumes
        // immediately after).
        reasonSpansCache = StyledText();
        reasonRenderedUpTo.clear();
        reasonClosedDirty = false;
      }
      paintLiveBlocks();
    }
  };


  const std::vector<SlashCommand> kSlashCommands = {
      {"/init", "", "/init",
       [&](const std::string&) {
         agent.initProject();
         appendLine("·cmd", "writing AGENTS.md…");
       }},
      {"/compact", "", "/compact",
       [&](const std::string&) {
          agent.compactNow();
          appendLine("·cmd", "compacting conversation context…");
        }},

      {"/thinking", "", "/thinking",
       [&](const std::string&) {
         // opencode's thinking mode cycle: show -> hide -> show. The
         // binding (Ctrl+T) and the command drive the same toggle; the
         // choice persists in the agent's global KV so restarts keep it.
         toggleThinking();  // the block re-render IS the feedback — no
                            // command echo line (opencode shows none either)
       }},
      {"/models", "", "/models",
       [&](const std::string&) {
         // Fire-and-forget (mailbox-based): replies land back as
         // Info/ModelsFetched on the worker thread; appended below by the
         // post marshaling.
         appendLine("·info", "fetching models …");
         agent.fetchModels();
       }},
      {"/model", "", "/model <name>",
       [&](const std::string& arg) {
         if (arg.empty()) {
           appendLine("·cmd", "usage: /model <name>");
           return;
         }
         agent.setModel(arg);
         // NO gauge reset here (operator rule, 2026-09-28): peak occupancy
         // drops only at compaction. A smaller-window model switch triggers
         // compaction at the next request build, which re-peaks naturally —
         // resetting on switch would hide that overflow pressure.
         cfg.llama.model = arg;
         setStatus(busyNow.load(), /*tickSpinner=*/false);
         appendLine("·cmd", "model set to " + arg);
       }},
      {"/session", "", "/session <name|new> | /session delete <name>",
       [&](const std::string& arg) {
         if (arg.empty() || arg == "delete") {
           appendLine("·cmd", "usage: /session <name> | new | delete <name>");
           return;
         }
         if (arg.rfind("delete ", 0) == 0) {
           // Delete a named session and its history. eraseSession() refuses
           // to erase the session passed as its protectedSessionId — pass
           // the active session so the live agent state is never orphaned
           // by deleting the history out from under it.
           std::string name = arg.substr(7);
           nexus::ContextManager reader(cfg.dbPath, agent.sessionName());
           bool ok = reader.eraseSession(name);
           appendLine(ok ? "·cmd" : "·error",
                      ok ? "session deleted: " + name
                         : "session not found: " + name);
           return;
         }
         // Direct session switch: /session NAME (or "/session new" for a
         // fresh timestamped session).
         std::string name = arg;
         if (name == "new") {
           name = "ses-" + std::to_string(std::chrono::duration_cast<
                                               std::chrono::milliseconds>(
                                               std::chrono::system_clock::now()
                                                   .time_since_epoch())
                                               .count());
         }
         agent.setSession(name);
         appendLine("·cmd", "session → " + name);
         setStatus(busyNow.load(), /*tickSpinner=*/false);
       }},
      {"/sessions", "", "/sessions",
       [&](const std::string&) {
         // Open a picker with all sessions of this DB, newest first. Uses a
         // short-lived reader on cfg.dbPath (same file the Agent holds open).
         auto sessions = agent.sessionName();
         nexus::ContextManager reader(cfg.dbPath);
         auto all = reader.listSessions();
         if (all.empty()) {
           appendLine("·info", "no sessions in DB yet");
           return;
         }
         auto dlg = std::make_shared<PickerDialog>(&app);
         dlg->set_title(" current: " + sessions + " — Enter switches ");

         auto list = std::make_shared<ScrollableVertical>();
         for (const auto& entry : all) {
           const std::string& id = entry.first;
           auto btn = std::make_shared<Button>(id);
           btn->fixed_height = 1;
           // One pick action shared by click, Enter (dlg->actions), and the
           // Up/Down row highlight (dlg->rows) so the picker works by keyboard.
           auto pick = [id, dlg_weak = std::weak_ptr<PickerDialog>(dlg),
                        &agent, &app, &appendLine]() {
             agent.setSession(id);
             appendLine("·cmd", "session → " + id);
             if (auto d = dlg_weak.lock()) d->dismiss();
           };
           btn->set_on_click(pick);
           dlg->rows.push_back(btn);
           dlg->actions.push_back(pick);
           list->add(btn);
         }
         auto sz = Terminal::getSize();
         dlg->fixed_height = std::min((int)all.size() + 4,
                                      std::max(5, sz.second - 4));
         dlg->fixed_width = std::min(64, std::max(20, sz.first - 4));
         dlg->height = dlg->fixed_height;
         dlg->width = dlg->fixed_width;
         dlg->add(list);
         dlg->list = list;  // select() dereferences dlg->list->scroll_offset
         dlg->swallow_next_enter = true;  // drop the Enter that typed /sessions
         input->set_focus(false);
         dlg->on_close = [&input, &lastFocused, &reflectFocus]() {
           input->set_focus(true);
           lastFocused = true;
           reflectFocus();
         };
         dlg->open();
         dlg->select(0);
       }},
      {"/theme", "", "/theme",
       [&](const std::string&) {
         // Live theme picker: applies Theme::set_theme immediately so the
         // whole surface repaints under the cursor. The in-memory cfg.theme
         // is updated so a later re-render (and the "(current)" marker)
         // reflects the live choice; it is NOT written back to config.json
         // (that stays a manual, committed-file edit — consistent with the
         // model/session picks).
         auto dlg = std::make_shared<PickerDialog>(&app);
         dlg->set_title(" pick a theme: Up/Down, Enter selects, Esc closes ");
         std::weak_ptr<PickerDialog> dlg_weak = dlg;
         auto list = std::make_shared<ScrollableVertical>();
         for (const std::string& name : nexus::themeNames()) {
           std::string label = name;
           if (name == cfg.theme) label += "  (current)";
           auto btn = std::make_shared<Button>(label);
           btn->fixed_height = 1;
           auto pick = [name, dlg_weak, &app, &cfg, &appendLine]() {
             Theme::set_theme(nexus::themeFromName(name));
             cfg.theme = name;
             appendLine("·cmd", "theme set to " + name);
             if (auto d = dlg_weak.lock()) d->dismiss();
           };
           btn->set_on_click(pick);
           dlg->rows.push_back(btn);
           dlg->actions.push_back(pick);
           list->add(btn);
         }
         auto sz = Terminal::getSize();
         dlg->fixed_height = std::min((int)nexus::themeNames().size() + 4,
                                      std::max(5, sz.second - 4));
         dlg->fixed_width = std::min(48, std::max(20, sz.first - 4));
         dlg->height = dlg->fixed_height;
         dlg->width = dlg->fixed_width;
         dlg->add(list);
         dlg->list = list;  // select() dereferences dlg->list->scroll_offset
         dlg->swallow_next_enter = true;  // drop the Enter that typed /theme
         input->set_focus(false);          // keep arrows/Enter off the input
         dlg->on_close = [&input, &lastFocused, &reflectFocus]() {
           input->set_focus(true);
           lastFocused = true;
           reflectFocus();
         };
         dlg->open();
         dlg->select(0);  // after open() so list height is real
       }},
      {"/help", "", "/help",
       [&](const std::string&) {
         // Generated from the table above — never hand-maintained.
         std::string line;
         for (size_t i = 0; i < kSlashCommands.size(); ++i) {
           if (i) line += " | ";
           line += kSlashCommands[i].usage;
         }
         appendLine("·help", line);
         appendLine("·help",
                    "tools: shell read_file write_file edit_file glob grep "
                    "web_search todo think remember ask_user");
          appendLine("·help",
                     "keys: Up/Dn/PgUp/PgDn scroll · Home/End jump · "
                     "Ctrl+T toggle thinking · Enter send (queues if busy) · "
                     "Ctrl+S steer into running turn · Esc/Ctrl+G interrupt");
        }},
      {"/quit", "/q", "/quit",
       [&](const std::string&) { app.quit(); }},
  };

  // Submission pipeline shared by Enter and Ctrl+S (kimi-code semantics):
  //   steer=false (Enter)  → new prompt; queued FIFO when a turn is running
  //   steer=true  (Ctrl+S) → while a turn runs, INJECT the text into the
  //                          current turn (model sees it after the current
  //                          tool batch); while idle it's a normal prompt.
  // Slash commands and ask_user answers are neither queued nor steered.
  auto submitInput = [&](bool steer) {
    // Dialogs (model picker) own Enter while open — registered keys fire
    // before dialog dispatch, so bail out here when one is on screen.
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    std::string text = input->get_value();
    // Empty input + Ctrl+S + a non-empty queue = "steer the queued text in"
    // (kimi-code folds editor-draft INTO the queued window for Ctrl+S).
    if (text.empty()) {
      if (steer && busyNow.load() && !queuedPrompts.empty()) {
        std::string merged;
        for (const auto& q : queuedPrompts) {
          if (!merged.empty()) merged += "\n";
          merged += q;
        }
        queuedPrompts.clear();
        agent.steer(merged);
        appendLine("·info", "steering the queued prompt(s) into the turn…");
      }
      return;
    }
    input->set_value("");

    // Pending ask_user question — the input is the ANSWER, not a new prompt.
    // EXCEPT for /quit (/q): the operator must always be able to leave
    // mid-question (the old routing made /quit answer the question and stay).
    if (pendingAsk.load() && text != "/quit" && text != "/q") {
      pendingAsk.store(false);
      appendLine("you", text);
      agent.answerAsk(text);
      return;
    }
    if (pendingAsk.load()) {
      // Falling through with /quit: resolve the pending ask empty so the
      // worker unwinds, then let command dispatch below do its thing.
      pendingAsk.store(false);
      agent.answerAsk("");
    }

    // Slash commands dispatch through the table above. A line matches a
    // command when it equals a name/alias, or begins with "<name> " (the
    // rest of the line is passed to the handler as its argument).
    for (const auto& cmd : kSlashCommands) {
      for (const std::string* nm : {&cmd.name, &cmd.alias}) {
        if (nm->empty()) continue;
        if (text == *nm) {
          cmd.run("");
          return;
        }
        if (text.rfind(*nm + " ", 0) == 0) {
          cmd.run(text.substr(nm->size() + 1));
          return;
        }
      }
    }

    // Any leading-"/" that reached here matched no command above — reject
    // it rather than silently sending a typo'd slash command to the model.
    if (text[0] == '/') {
      appendLine("·error", "unknown command: " + text + " (try /help)");
      return;
    }

    appendLine("you", text);
    rearmFollow();  // a submitted prompt = "take me to the new turn"
    traceScroll("submit: follow re-armed (explicit gesture)");
    const bool busy = busyNow.load();
    if (steer) {
      // Ctrl+S — kimi-code steer: while a turn runs, MOVE the queued
      // prompts + this line into the live turn (model sees them at the next
      // step boundary); idle, it's a plain prompt.
      if (busy) {
        std::string merged;
        for (const auto& q : queuedPrompts) {
          if (!merged.empty()) merged += "\n";
          merged += q;
        }
        queuedPrompts.clear();
        if (!merged.empty()) merged += "\n";
        merged += text;
        agent.steer(merged);
        traceScroll("steer: appended below live segment (Issue 2 site)");
        appendLine("·info", "steering the current turn…");
      } else if (!agent.submit(text)) {
        appendLine("!error", "agent is shutting down");
      }
    } else if (busy) {
      // Enter while busy: park the line in the UI-side queue (FIFO). Turn
      // end dispatches it; Ctrl+S pre-emptively folds it into the turn.
      queuedPrompts.push_back(text);
      appendLine("·info", "queued (" +
                              std::to_string(queuedPrompts.size()) +
                              ") — Ctrl+S steers it into this turn");
    } else {
      if (!agent.submit(text)) appendLine("!error", "agent is shutting down");
    }
  };
  auto onEnter = [&]() { submitInput(false); };
  app.register_key(13, onEnter, false, false, false, /*consume=*/false);
  app.register_key(10, onEnter, false, false, false, /*consume=*/false);
  // Allow both ESC (kbd-aware terminals send bare ESC) and Ctrl+G (a more
  // terminal-safe alternative: consult the key_codes binding for details —
  // either works to interrupt a running generation.
  auto cancel = [&]() {
    // When a dialog (like the model picker) is on screen, Esc belongs to it
    // (registered keys fire before dialog dispatch in nexustui and would
    // otherwise swallow the keypress AND interrupt the generation).
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    agent.interrupt();
    appendLine("·cmd", "interrupting current generation...");
  };
  // consume=false so Esc still reaches an open dialog when cancel opts out.
  app.register_key(27, cancel, false, false, false, /*consume=*/false);
  app.register_key('g', cancel, /*ctrl=*/true);  // Ctrl+G always works

  // Ctrl+S = steer: mid-turn it injects the text into the running turn;
  // idle it submits like Enter (so the binding never does nothing).
  auto sendNow = [&]() { submitInput(true); };
  app.register_key('s', sendNow, /*ctrl=*/true);

  // Focus-in (terminal ?1004 focus tracking): the soft keyboard's IME
  // unfocuses the terminal on every tap; focus-in is the wake signal.
  // Re-focus the prompt Input so typed text lands in the input line, not
  // nowhere. (The library re-arms the mouse DECSET family on this same
  // event and forwards it here with consume=false semantics.)
  app.register_key(1090, [&]() { input->set_focus(true); }, false, false,
                   false, /*consume=*/false);

  // Scroll keys: page-up / page-down scroll the transcript viewport *without*
  // yanking the tail back (scrollTail is a no-op when followTail is false
  // and scrollTail is always called by the append path). kimi-cli uses
  // Ctrl+e / Ctrl+y / arrows — PageUp/PageDown (1001/1002) are their own
  // emitted keys in nexustui.
  auto scrollBy = [&](int delta) {
    if (delta == 0) return;
    int maxScroll =
        std::max(0, transcript->content_height - transcript->height);
    followTail = false;
    transcript->scroll_offset += delta;
    if (transcript->scroll_offset > maxScroll) transcript->scroll_offset = maxScroll;
    if (transcript->scroll_offset < 0) transcript->scroll_offset = 0;
  };
  app.register_key(1001, [&] { scrollBy(-transcript->height); }, /*ctrl=*/false);
  app.register_key(1002, [&] { scrollBy(+transcript->height); }, /*ctrl=*/false);
  // Up/Down arrows scroll line-wise (nexustui key 1065/1066). consume=true so
  // the Input (which would otherwise swallow every key while focused) never
  // sees them — arrows are scrollback keys here, not editing keys.
  app.register_key(1065, [&] { scrollBy(-3); }, /*ctrl=*/false);
  app.register_key(1066, [&] { scrollBy(+3); }, /*ctrl=*/false);
  // Home/End: jump to the top / re-pin to the tail (End re-arms followTail).
  app.register_key(1003, [&] {
    followTail = false;
    transcript->scroll_offset = 0;
  }, /*ctrl=*/false);
  app.register_key(1004, [&] {
    traceScroll("end-key: follow re-armed (explicit gesture)");
    rearmFollow();
    scrollTail();
  }, /*ctrl=*/false);

  // Ctrl+T toggles thinking. nexustui decodes the Ctrl+T byte (20) into
  // key='t' with ctrl=true, so register with the ctrl modifier (NOT raw key
  // 20, which never matches).
  app.register_key('t', toggleThinking, /*ctrl=*/true);
  // Ctrl+P opens the command palette (/help) — the "ctrl+p commands" hint.
  auto openCommands = [&]() {
    appendLine("·help",
               "/init | /compact | /models | /model <name> | /session <name> "
               "| /sessions | /theme | /quit");
    appendLine("·help",
               "tools: shell read_file write_file edit_file glob grep "
               "web_search todo think remember ask_user");
    appendLine("·help",
               "keys: Up/Dn/PgUp/PgDn scroll · Home/End jump · Ctrl+T think · "
               "Enter send/queue · Ctrl+S steer · Esc/Ctrl+G interrupt · "
               "Ctrl+P commands");
  };
  app.register_key('p', openCommands, /*ctrl=*/true);

  // Intercept mouse wheel while over the transcript: PageUp/PageDown handles
  // pan-band scrolling; keeping the transcript off focus lets the input keep
  // typing focus (uncontaminated), and the wheel event should route there
  // directly. (Mouse wheel only goes to the focused widget — this also
  // resolves "can't scroll when typing" — we forward it to the transcript.)

  // Transcript pauses that follow tail when the scroll arrives via keys. The
  // tail is folled after each scroll via appendPara — scrolling away with
  // PgUp disables followTail until the user scrolls back to the bottom or
  // presses End.
  appendLine("·info", "nexus-agent ready — " +
                          std::to_string(cfg.llama.providers.size()) +
                          " provider(s) configured.");
  // nexustui's App::run assigns initial focus BEFORE its first layout pass (all
  // widgets still measure 0x0), so collect_focusables finds nothing — the
  // input ends up unfocused and typing would do nothing. Focus it explicitly;
  // the focused flag persists through the loop.
  input->set_focus(true);
  reflectFocus();  // light the prompt/transcript frames violet on entry
  agent.start();  // worker consumes submit()'s queue; UI loop owns main thread

  app.run(root);

  agent.stop();
  Logger::log("nexus-agent exiting", Logger::INFO, "main");
  return 0;
}

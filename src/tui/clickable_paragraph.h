#ifndef NEXUS_TUI_CLICKABLE_PARAGRAPH_H
#define NEXUS_TUI_CLICKABLE_PARAGRAPH_H

// ClickableParagraph: a Paragraph that fires `on_activate` on a CLICK —
// press+release within a 3-cell Manhattan tolerance (touchscreens and
// jittery mice always drift a few cells between tap-down and tap-up).
//
// Contract (unit-pinned by tests/test_clickable_paragraph.cpp):
//   * MOUSE events are handled ENTIRELY here — Paragraph::on_event's
//     selection path calls set_focus(true) on press, which on soft-keyboard
//     terminals (Android/Termux) surfaces the IME and swallows the tap.
//     Trade-off: tool-result rows don't support drag-selection; the tap
//     matters more, and the transcript still scrolls.
//   * The press anchor is WIDGET-LOCAL. Screen coordinates go stale when
//     the row moves between tap-down and tap-up (the transcript's tail
//     re-pin shifts every row during a streaming turn), which made the
//     row's own movement count as finger drift and killed taps mid-turn.
//     Local coords measure finger drift only.
//   * WHEEL events pass through (return false) so the transcript stays
//     scrollable while the cursor is over a result row.
//   * Out-of-bounds events pass through; in-bounds press/drag/release are
//     consumed (no selection starts, no focus steal).
//   * Non-mouse events defer to Paragraph::on_event.

#include <nexus_tui.hpp>
#include <cstdlib>
#include <functional>
#include <memory>

namespace nexustui {

class ClickableParagraph : public Paragraph {
 public:
  std::function<void()> on_activate;
  using Paragraph::Paragraph;

  bool on_event(const Event& e) override {
    if (e.is_mouse_event()) {
      if (!contains(e.x, e.y)) return false;
      // Wheel bubbles to the scroll container — consuming it here made
      // wheel-scrolling dead over every tool-result row.
      if (e.mouse_wheel()) return false;
      if (e.mouse_left() && !e.mouse_motion()) {
        pressed_ = true;
        // Widget-LOCAL anchor: the tolerance must measure finger drift,
        // not the row's own movement (tail re-pin during streaming).
        px_ = e.x - x;
        py_ = e.y - y;
        return true;  // consume the press: no focus steal, no IME
      }
      if (e.mouse_release() && pressed_) {
        pressed_ = false;
        const int dist = std::abs((e.x - x) - px_) + std::abs((e.y - y) - py_);
        if (dist <= 3 && on_activate) {
          on_activate();
          return true;
        }
      }
      // In-bounds DRAG beyond tap tolerance = SCROLL intent, not a click:
      // bubble it so TailScroll's drag-to-scroll takes over. Small motions
      // stay consumed (tap jitter must not scroll).
      if (px_ != -32768 &&
          std::abs((e.x - x) - px_) + std::abs((e.y - y) - py_) > 3)
        return false;
      return true;
    }
    return Paragraph::on_event(e);
  }

 private:
  bool pressed_ = false;
  int px_ = -32768, py_ = 0;  // press anchor, widget-local cells
};

/// Attach a click handler that resolves ITS OWN paragraph at click time
/// WITHOUT retaining it.
///
/// The handler is called with the paragraph (the caller usually needs the
/// paragraph's identity to resolve the row it owns). The paragraph holds
/// the callback, so a callback that captured the paragraph by shared_ptr
/// would form a CYCLE: the paragraph keeps itself alive — and so does its
/// expanded body — after the transcript drops the row. The callback holds
/// a weak_ptr instead: the row dies with its owner, and the handler is a
/// no-op once the row is gone.
///
/// @param para The row to attach to.
/// @param fn The handler; called with the (locked) paragraph.
template <typename Fn>
void attachSelfClick(const std::shared_ptr<ClickableParagraph>& para, Fn fn) {
  if (!para) return;
  std::weak_ptr<ClickableParagraph> weak = para;
  para->on_activate = [weak, fn]() {
    if (auto self = weak.lock()) fn(self);
  };
}

}  // namespace nexustui

#endif  // NEXUS_TUI_CLICKABLE_PARAGRAPH_H

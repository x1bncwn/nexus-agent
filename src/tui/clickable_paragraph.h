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

#include "core/logger.hpp"

namespace nexustui {

class ClickableParagraph : public Paragraph {
 public:
  std::function<void()> on_activate;
  using Paragraph::Paragraph;

  bool on_event(const Event& e) override {
    if (e.is_mouse_event()) {
      // DIAGNOSTIC: log every mouse event that reaches the widget (grep
      // [tap] in nexus-agent.log). If a tap produces no [tap] lines at all,
      // the event never got this far — the delivery chain dropped it.
      Logger::log("[tap] btn=" + std::to_string(e.button) +
                      " x=" + std::to_string(e.x) + " y=" + std::to_string(e.y) +
                      " rel=" + (e.mouse_release() ? "1" : "0") +
                      " lft=" + (e.mouse_left() ? "1" : "0") +
                      " mot=" + (e.mouse_motion() ? "1" : "0") +
                      " whl=" + (e.mouse_wheel() ? "1" : "0") +
                      " in=" + (contains(e.x, e.y) ? "1" : "0") +
                      " held=" + (pressed_ ? "1" : "0"),
                  Logger::DEBUG, "ticpar");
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
        Logger::log("[tap] release dist=" + std::to_string(dist) +
                        " has_cb=" + std::to_string(on_activate ? 1 : 0),
                    Logger::DEBUG, "ticpar");
        if (dist <= 3 && on_activate) {
          Logger::log("[tap] activate", Logger::DEBUG, "ticpar");
          on_activate();
          return true;
        }
      }
      return true;  // in-bounds motion/drag: consumed (no selection starts)
    }
    return Paragraph::on_event(e);
  }

 private:
  bool pressed_ = false;
  int px_ = 0, py_ = 0;  // press anchor, widget-local cells
};

}  // namespace nexustui

#endif  // NEXUS_TUI_CLICKABLE_PARAGRAPH_H

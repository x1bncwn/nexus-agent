// The TAP CAPTURE: the press→release pairing in the transcript's mouse
// router.
//
// THE BUG (the 2026-11-23 live proof): a streaming row MOVES between the
// press and the release — the tail re-pins under the growing content — so
// the CONTENT position under the finger changes: the release maps to a
// DIFFERENT part, the tapped widget never sees its release, and the tap is
// lost. The operator's live reasoning block expanded on the first click
// (the body was collapsed, nothing moved) but the collapse click never
// fired (the body was streaming, the view re-pinned under the finger).
//
// THE CONTRACT: the widget that consumed the PRESS is CAPTURED (with its
// geometry at that moment), and the release is routed to it with that
// geometry restored — so the widget-local anchor measures the FINGER's
// drift only, and the row's own movement never eats the tap.
#ifndef NEXUS_TUI_TAP_CAPTURE_H
#define NEXUS_TUI_TAP_CAPTURE_H

#include <memory>
#include <utility>

#include <nexus_tui.hpp>

namespace nexus {

/// The captured press: the widget that consumed it + its geometry then.
///
/// UI-thread only (the transcript's mouse router owns it). The capture is
/// one-shot: the release disarms it.
class TapCapture {
 public:
  /// Capture the press: the widget and the geometry it had at that moment.
  void capture(const std::shared_ptr<nexustui::Widget>& widget, int x, int y) {
    widget_ = widget;
    pressX_ = x;
    pressY_ = y;
  }

  /// True while a press is pending its release.
  bool armed() const { return static_cast<bool>(widget_); }

  /// The captured widget (null when disarmed).
  const std::shared_ptr<nexustui::Widget>& widget() const { return widget_; }

  /// The captured widget's x at press time.
  int pressX() const { return pressX_; }

  /// The captured widget's y at press time.
  int pressY() const { return pressY_; }

  /// Run `fn` with the captured widget placed at its PRESS-time geometry,
  /// then restore the widget's geometry (the paint owns it).
  ///
  /// @param fn the release handler; it receives the captured widget and
  ///        returns true when it consumed the event.
  /// @return what `fn` returned (false when nothing is captured).
  template <typename Fn>
  bool withPressGeometry(Fn&& fn) {
    if (!widget_) return false;
    std::shared_ptr<nexustui::Widget> w = widget_;
    const int sx = w->x;
    const int sy = w->y;
    w->x = pressX_;
    w->y = pressY_;
    const bool consumed = fn(w);
    w->x = sx;
    w->y = sy;
    return consumed;
  }

  /// Disarm the capture (the release was routed, or the press was a drag).
  void clear() {
    widget_.reset();
    pressX_ = 0;
    pressY_ = 0;
  }

 private:
  std::shared_ptr<nexustui::Widget> widget_;
  int pressX_ = 0;
  int pressY_ = 0;
};

}  // namespace nexus

#endif  // NEXUS_TUI_TAP_CAPTURE_H

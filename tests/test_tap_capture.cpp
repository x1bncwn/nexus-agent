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
#include <cstdio>
#include <memory>

#include <nexus_tui.hpp>

#include "tui/tap_capture.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

/// A concrete widget (nexustui::Widget's render is pure virtual).
class FakeWidget : public nexustui::Widget {
 public:
  int renders = 0;
  void render(nexustui::Buffer&) override { ++renders; }
};

int main() {
  // --- the EMPTY capture: nothing is armed ------------------------------
  {
    nexus::TapCapture cap;
    CHECK(!cap.armed());
    CHECK(!cap.widget());
  }

  // --- the CAPTURE: the widget + its press-time geometry ----------------
  {
    auto w = std::make_shared<FakeWidget>();
    w->x = 10;
    w->y = 20;
    nexus::TapCapture cap;
    cap.capture(w, 10, 20);
    CHECK(cap.armed());
    CHECK(cap.widget() == w);
    CHECK(cap.pressX() == 10);
    CHECK(cap.pressY() == 20);
  }

  // --- the ROUTING: the callback sees the PRESS-time geometry, and the
  //     widget's geometry is RESTORED afterwards --------------------------
  {
    auto w = std::make_shared<FakeWidget>();
    w->x = 10;
    w->y = 20;
    nexus::TapCapture cap;
    cap.capture(w, 10, 20);

    // THE CONTENT MOVED under the finger (the tail re-pinned): the router
    // re-placed the widget at its NEW position.
    w->x = 99;
    w->y = 98;

    int seenX = -1;
    int seenY = -1;
    const bool routed =
        cap.withPressGeometry([&](const std::shared_ptr<nexustui::Widget>& t) {
          seenX = t->x;
          seenY = t->y;
          return true;
        });
    CHECK(routed);
    CHECK(seenX == 10);
    CHECK(seenY == 20);
    // The widget's geometry is restored — the paint owns it.
    CHECK(w->x == 99);
    CHECK(w->y == 98);
  }

  // --- the DISARM: the capture is one-shot ------------------------------
  {
    auto w = std::make_shared<FakeWidget>();
    nexus::TapCapture cap;
    cap.capture(w, 1, 2);
    cap.clear();
    CHECK(!cap.armed());
    CHECK(!cap.widget());
  }

  if (failures == 0) std::printf("tap_capture: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

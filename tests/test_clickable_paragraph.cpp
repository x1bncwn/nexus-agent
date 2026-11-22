// ClickableParagraph contract test: the transcript's click-to-expand state
// machine. Pure widget logic — synthetic Mouse events, no terminal.
//
// Pins the two behaviors that broke in the field:
//   1. Tap anchoring is WIDGET-LOCAL: a row that moves between tap-down
//      and tap-up (tail re-pin during a streaming turn) must still
//      activate — the tolerance measures finger drift, not row movement.
//   2. Wheel events pass through: the transcript stays scrollable while
//      the cursor is over a result row.

#include <cassert>
#include <cstdio>
#include <memory>
#include "tui/clickable_paragraph.h"

using namespace nexustui;

namespace {

Event mouse(int x, int y, int button) {
  Event e;
  e.type = EventType::Mouse;
  e.x = x;
  e.y = y;
  e.button = button;
  return e;
}

// SGR encodings: press=0, release=3, motion-with-left-held=32, wheel=64.
Event pressEv(int x, int y) { return mouse(x, y, 0); }
Event releaseEv(int x, int y) { return mouse(x, y, 3); }
Event dragEv(int x, int y) { return mouse(x, y, 32); }
Event wheelEv(int x, int y) { return mouse(x, y, 64); }

int activations = 0;

std::shared_ptr<ClickableParagraph> makeRow(int x, int y, int w, int h) {
  auto p = std::make_shared<ClickableParagraph>(StyledText("result body"));
  p->x = x;
  p->y = y;
  p->width = w;
  p->height = h;
  p->on_activate = [] { ++activations; };
  return p;
}

}  // namespace

int main() {
  // 1. Clean click activates.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(p->on_event(pressEv(20, 6)));
    assert(p->on_event(releaseEv(20, 6)));
    assert(activations == 1);
  }

  // 2. Touch jitter within the 3-cell tolerance activates.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(p->on_event(pressEv(20, 6)));
    assert(p->on_event(dragEv(21, 6)));    // 1-cell jitter stays consumed;
                                           // only >3-cell drags bubble
    assert(p->on_event(releaseEv(21, 7)));  // total Manhattan 2 <= 3
    assert(activations == 1);
  }

  // 3. Drag BEYOND tolerance bubbles to the scroll container (touch
  //    scroll intent) and does NOT activate on release.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(p->on_event(pressEv(20, 6)));
    assert(!p->on_event(dragEv(26, 6)));   // 6 cells: bubbles to scroll
    assert(!p->on_event(releaseEv(30, 6)));  // 10 cells: no activate
    assert(activations == 0);
  }

  // 4. Drag beyond tolerance does NOT activate.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(p->on_event(pressEv(20, 6)));
    assert(!p->on_event(releaseEv(30, 6)));  // 10 cells away: no activate,
                                             // bubbles to scroll
    assert(activations == 0);
  }

  // 5. THE FIELD BUG: row moved between tap-down and tap-up (tail re-pin
  //    during streaming) — screen-coord anchoring counted the row's own
  //    5-row shift as finger drift and killed the tap. Local coords must
  //    not: same cell OF THE ROW still activates.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(p->on_event(pressEv(20, 6)));
    p->y = 10;  // row re-pinned 5 rows down, finger stood still
    assert(p->on_event(releaseEv(20, 11)));
    assert(activations == 1);
  }

  // 5. Row movement PLUS real finger drift: local coords measure the
  //    drift only (2 cells -> activates; old screen-coord code saw 7).
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(p->on_event(pressEv(20, 6)));
    p->y = 10;
    assert(p->on_event(releaseEv(21, 12)));  // local (11,2) vs (10,1) = 2
    assert(activations == 1);
  }

  // 6. Wheel events pass through (transcript scrollable over rows).
  {
    auto p = makeRow(10, 5, 80, 3);
    assert(!p->on_event(wheelEv(20, 6)));
  }

  // 7. Out-of-bounds events pass through, no activation.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    assert(!p->on_event(pressEv(200, 6)));
    assert(!p->on_event(releaseEv(200, 6)));
    assert(activations == 0);
  }

  // 8. Release without a prior press: consumed in-bounds, no activation.
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    p->on_event(releaseEv(20, 6));
    assert(activations == 0);
  }

  // 9. Toggle: a second click fires again (expand -> collapse).
  {
    activations = 0;
    auto p = makeRow(10, 5, 80, 3);
    p->on_event(pressEv(20, 6));
    p->on_event(releaseEv(20, 6));
    p->on_event(pressEv(20, 6));
    p->on_event(releaseEv(20, 6));
    assert(activations == 2);
  }

  // 10. THE SELF-REFERENCING CLICK HANDLER (the thought rows): the handler
  //     resolves its OWN paragraph at click time, so it must NOT capture it
  //     by shared_ptr — the paragraph holds the callback and the callback
  //     holds the paragraph: a CYCLE that keeps the row (and its expanded
  //     body) alive after the transcript drops it. The handler holds a
  //     weak_ptr instead, so the row dies with its owner.
  {
    std::weak_ptr<ClickableParagraph> weak;
    int fired = 0;
    {
      auto p = std::make_shared<ClickableParagraph>(StyledText("thought row"));
      p->x = 10;
      p->y = 5;
      p->width = 80;
      p->height = 1;
      weak = p;
      attachSelfClick(p, [&](const std::shared_ptr<ClickableParagraph>& self) {
        assert(self != nullptr);
        ++fired;
      });
      // The click still works (the handler resolves the row).
      assert(p->on_event(pressEv(20, 5)));
      assert(p->on_event(releaseEv(20, 5)));
      assert(fired == 1);
    }
    // The row is GONE: no cycle kept it alive.
    assert(weak.expired());
  }

  std::printf("test_clickable_paragraph: all 10 cases passed\n");
  return 0;
}

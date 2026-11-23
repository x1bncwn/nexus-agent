// Input: the OPT-IN read-only composer + the multiline placeholder.
//
// Two fork capabilities live here (the operator's 2026-11-22 bundle):
//
// 1. `read_only` — the widget had NO way to refuse input: `on_event`
//    called `set_focus(true)` on a mouse press and `Widget::set_focus`
//    ignores `focusable`, so an app that set `focusable = false` still
//    got a focusable, typable composer (a click re-enabled typing). The
//    flag refuses the key mutations AND the mouse-press focus.
//
// 2. The MULTILINE PLACEHOLDER — `render_multiline` never painted the
//    placeholder (the placeholder branch lived only in the single-line
//    path), so a multiline composer showed NO placeholder at all. The
//    app's composer is multiline, so the app's own placeholder never
//    showed — and the read-only LANE'S NOTICE rides that placeholder.
#include <cstdio>
#include <string>

#include <nexus_tui.hpp>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using namespace nexustui;

/// A key event that would insert a character.
static Event keyEvent(int key) {
  Event e;
  e.type = EventType::Key;
  e.key = key;
  return e;
}

/// A left mouse press at the widget's origin.
static Event pressEvent() {
  Event e;
  e.type = EventType::Mouse;
  e.button = 0;   // the left button (no motion, no wheel)
  e.x = 0;
  e.y = 0;
  e.click_count = 1;
  return e;
}

/// A bracketed paste.
static Event pasteEvent(const std::string& text) {
  Event e;
  e.type = EventType::Paste;
  e.paste_text = text;
  return e;
}

/// An input with a realized geometry (the mouse path needs one).
static std::shared_ptr<Input> makeInput() {
  auto in = std::make_shared<Input>();
  in->x = 0;
  in->y = 0;
  in->width = 20;
  in->height = 1;
  return in;
}

int main() {
  // --- 1. The DEFAULT: the composer types (upstream's behavior) ---------
  {
    auto in = makeInput();
    in->set_focus(true);
    in->on_event(keyEvent('x'));
    CHECK(in->get_value() == "x");
    in->set_focus(false);
  }

  // --- 2. THE READ-ONLY COMPOSER: the keys do nothing -------------------
  {
    auto in = makeInput();
    in->read_only = true;
    in->set_focus(true);
    in->on_event(keyEvent('x'));
    CHECK(in->get_value().empty());
    // The backspace does nothing either.
    in->set_value("abc");
    in->on_event(keyEvent(8));   // backspace
    CHECK(in->get_value() == "abc");
    in->set_focus(false);
  }

  // --- 3. THE READ-ONLY COMPOSER: a paste does nothing ------------------
  {
    auto in = makeInput();
    in->read_only = true;
    in->set_focus(true);
    in->on_event(pasteEvent("pasted"));
    CHECK(in->get_value().empty());
    in->set_focus(false);
  }

  // --- 4. THE READ-ONLY COMPOSER: a CLICK does not focus it -------------
  {
    auto in = makeInput();
    in->read_only = true;
    in->set_focus(false);
    in->on_event(pressEvent());
    CHECK(!in->has_focus());
    // The default composer DOES take the focus on a click (upstream).
    auto editable = makeInput();
    editable->set_focus(false);
    editable->on_event(pressEvent());
    CHECK(editable->has_focus());
    editable->set_focus(false);
  }

  // --- 5. THE MULTILINE PLACEHOLDER: an empty composer shows it --------
  {
    auto in = makeInput();
    in->multiline = true;
    in->placeholder = "PH";
    in->set_value("");
    Buffer buf(20, 1);
    buf.set(0, 0, Cell());
    in->render(buf);
    CHECK(buf.get(0, 0).content == "P");
    CHECK(buf.get(1, 0).content == "H");
  }

  // --- 6. THE MULTILINE PLACEHOLDER: a typed composer shows the VALUE ---
  {
    auto in = makeInput();
    in->multiline = true;
    in->placeholder = "PH";
    in->set_value("Z");
    Buffer buf(20, 1);
    buf.set(0, 0, Cell());
    in->render(buf);
    CHECK(buf.get(0, 0).content == "Z");
    CHECK(buf.get(1, 0).content != "H");
  }

  if (failures == 0) std::printf("input_readonly: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

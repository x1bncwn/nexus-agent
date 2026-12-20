// The picker's ONE-SHOT activation state (src/tui/picker_activation.h) AND
// the REAL nexustui dispatch order (third_party/nexus-tui/nexus_tui.hpp).
//
// WHY THE FORK-LINKED PROBE (2026-12-03): the previous version of this test
// simulated a dispatch that CANNOT HAPPEN — it called `routeEnter` and then
// `rowActivate` as if BOTH saw the same Enter. In the fork the Button's
// activate path CONSUMES the event (Button::on_event returns true), so the
// dialog's own on_event never runs for that Enter, and the order is:
//
//   1. the registered keys (App::run, nexus_tui.hpp :17777) — Enter is
//      registered with consume=false ✓ so the event CONTINUES ✓;
//   2. the FOCUSED widget (nexus_tui.hpp :17791) — and a consumed event
//      SKIPS the rest of the dispatch ✓;
//   3. the dialogs (last, inside the root dispatch).
//
// The probe below mirrors exactly that order against the REAL fork classes
// (App's registered-key table, Widget's static focus, Button's activate and
// click paths) and drives the REAL production gate
// (nexus::PickerActivation::wrap) — so it pins the actual defect: the Enter
// that OPENED the picker must not pick its first row.
#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nexus_tui.hpp>

#include "tui/picker_activation.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

/// The peek at the fork's protected static focus — the dispatch's step 2
/// asks the STATIC focused widget ✓, and a subclass can read it ✓.
class FocusPeek : public nexustui::Widget {
 public:
  static nexustui::Widget* current() { return focused_widget_; }
  void render(nexustui::Buffer&) override {}
};

/// A mini picker in the PRODUCTION shape (src/main.cpp's PickerDialog):
/// the rows are Buttons whose on_click is the WRAPPED action ✓, and
/// routeEnter runs the SAME wrapped action ✓.
class ProbePicker {
 public:
  std::shared_ptr<nexus::PickerActivation> activation =
      std::make_shared<nexus::PickerActivation>();
  std::vector<std::shared_ptr<nexustui::Button>> rows;
  std::vector<std::function<void()>> actions;
  int selected = 0;
  bool is_open = false;

  void addRow(const std::string& label, std::function<void()> action) {
    auto wrapped = nexus::PickerActivation::wrap(activation, action);
    actions.push_back(wrapped);
    auto btn = std::make_shared<nexustui::Button>(nexustui::StyledText(label),
                                                  wrapped);
    btn->width = 24;
    btn->height = 1;
    rows.push_back(btn);
  }

  /// The production `select()` — it moves the fork's STATIC focus to the
  /// selected row ✓ (Widget::set_focus), which is what makes the Button's
  /// activate path reachable in the same dispatch ✓.
  void select(int i) {
    if (rows.empty()) return;
    selected = std::max(0, std::min(i, (int)rows.size() - 1));
    for (size_t k = 0; k < rows.size(); ++k)
      rows[k]->set_focus((int)k == selected);
  }

  /// The production `routeEnter()` — the app's registered key runs the
  /// selected row's wrapped action ✓.
  void routeEnter() {
    if (!is_open) return;
    if (selected < (int)actions.size()) actions[selected]();
  }

  /// The production dialog's own Enter path ✓ (the third dispatch path).
  bool on_event(const nexustui::Event& e) {
    if (!is_open) return false;
    if (e.is_key_event() && e.is_enter() && selected < (int)actions.size()) {
      actions[selected]();
      return true;
    }
    return false;
  }
};

/// The fork's dispatch order, mirrored exactly (App::run, nexus_tui.hpp
/// :17777 → :17791 → the dialogs).
static void dispatchEnter(nexustui::App& app, ProbePicker& picker,
                          const nexustui::Event& enter) {
  // STEP 1.7 — the registered keys (consume=false → the event continues).
  nexustui::App::KeyBinding kv{enter.key, enter.ctrl, enter.alt, enter.shift};
  auto it = app.key_events_.find(kv);
  if (it != app.key_events_.end()) it->second.callback();

  // STEP 2 — the focused widget; a consumed event skips the rest.
  if (nexustui::Widget* focused = FocusPeek::current()) {
    if (focused->on_event(enter)) return;
  }

  // STEP 3 — the dialogs.
  picker.on_event(enter);
}

static nexustui::Event enterEvent() {
  nexustui::Event e;
  e.type = nexustui::EventType::Key;
  e.key = 13;  // Enter
  return e;
}

int main() {
  const nexustui::Event enter = enterEvent();

  // --- the pure state: the gate runs the action at most once -----------
  {
    nexus::PickerActivation act;
    CHECK(act.allowAction());
    CHECK(!act.allowAction());
    CHECK(!act.allowAction());
  }

  // --- the pure state: the ghost is dropped and does NOT burn the claim
  //     (the operator's NEXT Enter is the deliberate one ✓) -------------
  {
    nexus::PickerActivation act;
    act.armGhostEnter();
    CHECK(!act.allowAction());  // the ghost: dropped ✓
    CHECK(act.allowAction());   // the deliberate Enter ✓
    CHECK(!act.allowAction());  // the duplicate dispatch ✓
  }

  // --- the ENTER-OPENED picker (/sessions, /theme) ---------------------
  // The Enter that OPENED the picker is still in flight: the slash-command
  // handler opened the picker from inside the Enter-key handler, so the
  // picker opened AND the row took the focus — and the SAME Enter then
  // reaches the focused Button, whose activate path fires the row's
  // action. The first row must NOT be applied (the 2026-12-03 defect).
  {
    int activations = 0;
    nexustui::App app;
    ProbePicker picker;
    picker.addRow("row 0 (the FIRST session)", [&] { ++activations; });
    app.register_key(
        13,
        [&] {
          // The app's onEnter (src/main.cpp): an open picker owns Enter ✓;
          // otherwise the input is submitted — and the slash command opens
          // the picker, arming the ghost ✓ and selecting row 0 ✓.
          if (picker.is_open) {
            picker.routeEnter();
            return;
          }
          picker.activation->armGhostEnter();
          picker.is_open = true;
          picker.select(0);
        },
        false, false, false, /*consume=*/false);

    dispatchEnter(app, picker, enter);  // the GHOST Enter
    CHECK(activations == 0);             // ... and it picks NOTHING ✓

    dispatchEnter(app, picker, enter);  // the deliberate Enter
    CHECK(activations == 1);             // ... and it picks ONCE ✓
  }

  // --- a picker NOT opened by Enter (the /models picker) ---------------
  // No Enter is in flight, so the operator's first deliberate Enter picks
  // the selected row — exactly once (the registered key runs it, the
  // focused row's activate path is refused by the claim ✓).
  {
    int activations = 0;
    nexustui::App app;
    ProbePicker picker;
    picker.addRow("row 0", [&] { ++activations; });
    picker.is_open = true;
    picker.select(0);
    app.register_key(13,
                     [&] { if (picker.is_open) picker.routeEnter(); }, false,
                     false, false, /*consume=*/false);

    dispatchEnter(app, picker, enter);
    CHECK(activations == 1);
  }

  // --- a MOUSE click on the row ---------------------------------------
  // The fork's Button needs hover → press → release before it clicks ✓
  // (the first mouse event only changes the hover state ✓).
  {
    int activations = 0;
    nexustui::App app;
    ProbePicker picker;
    picker.addRow("row 0", [&] { ++activations; });
    picker.is_open = true;
    picker.select(0);

    nexustui::Event down;
    down.type = nexustui::EventType::Mouse;
    down.x = 1;
    down.y = 0;
    down.button = 0;  // left
    nexustui::Event up = down;
    up.button = 3;  // release
    picker.rows[0]->on_event(down);  // hover
    picker.rows[0]->on_event(down);  // press
    picker.rows[0]->on_event(up);    // release → the click ✓
    CHECK(activations == 1);
  }

  if (failures == 0) std::printf("picker_activation: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

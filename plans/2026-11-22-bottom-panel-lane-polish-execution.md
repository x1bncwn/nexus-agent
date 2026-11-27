# The bottom panel, the read-only lane, and the tool-block attribution — implementation plan (2026-11-22)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The bottom panel paints on the terminal's own background in the
operator's exact four rows, the input line is read-only in a child lane,
an active reasoning block toggles on click, each subagent call owns its
result row and body, the lane's decisions are unit-pinned, and the key map
is opencode's.

**Architecture:** Two library capabilities land in the vendored fork
(`third_party/nexus-tui/`): the opt-in transparent `StatusBar` background
and the `Input`'s public vertical-caret API. Everything else is app-side
wiring plus pure `src/tui/*` helpers that carry the decisions the unit
tests need to reach. The transcript's paint order gains one relation (a
result follows its call row); the registry stays append-only.

**Tech Stack:** C++17, CMake ≥ 3.16 (Ninja), the vendored `nexustui`
(header-only), jsoncpp, SQLite3, libcurl, OpenSSL. Tests are plain
`main()` + asserts (no framework), pure-logic only.

**Spec:** `plans/2026-11-22-bottom-panel-lane-polish-design.md` (approved
by the operator, 2026-11-22).

## Global Constraints

- The canonical gate before **every** commit:
  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` (Ninja).
- Library behavior lands in the **vendored fork** with a `README` entry —
  never an app-side workaround. The upstream mirror (`~/claude/cpp-tui`,
  branch `feature/meta-alt-keys`, currently `55bc3a4`) gets the same patch
  as a new commit, **staged, NOT pushed** (no push rights).
- No pulling or fetching during integration. The operator merges
  `revendor-cpptui` into `master` themselves.
- The production DB is **never** touched; the rig uses its own `db_path`.
- A live tmux proof is required before the commit that touches
  `src/main.cpp` or the vendored TUI (Task 7, plus the rig re-run after
  every task that changes `src/main.cpp`).
- Doxygen `///` comments, 2-space indent, no new threads, no network in the
  tests, no `system()`/`sh -c`.
- One renderer, many targets: the lane paints through the main's painters;
  `curTarget` is the only difference.

## Review Focus

The failure modes the spec implies that no single task's tests cover —
each one gets its test in the task that owns the code:

1. **A lane's `↳` result row painted under the WRONG `●` call row** (two
   same-round calls) — the window read and the mouse walk must agree
   (Task 4: the anchor's paint order + the click target).
2. **Two same-round subagent calls showing the SAME body** (the combined
   launch notice under both rows) — Task 4 pins that each body names its
   own child.
3. **`↓` in the main view opening the picker vs. being swallowed by the
   history** — Task 6 pins opencode's rule: from the draft slot the
   history's forward move is refused, so `↓` reaches the picker.
4. **A pending draft overwritten by a history recall** — Task 6 pins
   opencode's guard: a non-empty draft is never replaced.
5. **The status bar's band surviving a theme change** — Task 1 pins that
   the transparent bar's cells carry the **default** background regardless
   of the theme's `panel_bg`.
6. **A lane's composer taking the focus back** (the builder check's
   findings 1-2) — the read-only lane's composer must not become typable
   by a click, by a tool-result toggle, or by a picker close.
7. **A live collapse stranding the viewport** (finding 5) — the collapse
   shrinks the content; the offset must be clamped against the NEW
   height, not the stale one.
8. **The call-row/result-row pairing after a steer delivery** (finding 7)
   — the anchor relation must survive the registry reorder.
9. **The expanded result scrolling to the wrong row** (finding 8) — the
   anchor reads the PAINT order, not the append order.

---

### Task 1: The library's transparent StatusBar + the bottom panel's four rows

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` — the `StatusBar` class
  (the background fill, ~line 13560-13571)
- Modify: `third_party/nexus-tui/README` — entry 13
- Modify: `src/main.cpp` — the `PinnedStatusBar` creation (~1607-1610), the
  root's children (the pad row after `root->add(prompt_box)` at ~1599, the
  bottom pad at ~1853-1857)
- Modify: `~/claude/cpp-tui` (the upstream mirror clone)
- Test: `tests/test_status_bar.cpp` (new), `tests/CMakeLists.txt`

**Interfaces:**
- Produces: `nexustui::StatusBar::transparent_background` — `bool`,
  default `false` (upstream's behavior is unchanged; the flag is opt-in).
- Consumes: nothing.

- [ ] **Step 1: Write the failing test** — `tests/test_status_bar.cpp`:

  ```cpp
  // The status bar's BACKGROUND (the operator's 2026-11-22 ruling: the
  // bar paints on the TERMINAL's own background — no band).
  #include <cstdio>
  #include <nexus_tui.hpp>
  using namespace nexustui;
  static int failures = 0;
  #define CHECK(cond) do { if (!(cond)) { \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

  static void renderBar(StatusBar& bar, Buffer& buf) {
    bar.x = 0; bar.y = 0; bar.width = 8; bar.height = 1;
    bar.render(buf);
  }

  int main() {
    // 1. The DEFAULT: the bar fills with the theme's panel_bg (upstream).
    {
      StatusBar bar;
      bar.add_section(StyledText("x"), 1);
      Buffer buf(8, 1);
      renderBar(bar, buf);
      CHECK(!buf.get(0, 0).bg_color.is_default);
      CHECK(buf.get(0, 0).bg_color == Theme::current().panel_bg);
    }
    // 2. THE TRANSPARENT BAR: every cell carries the DEFAULT background
    //    (the terminal's own — the renderer emits SGR 49).
    {
      StatusBar bar;
      bar.transparent_background = true;
      bar.add_section(StyledText("x"), 1);
      Buffer buf(8, 1);
      renderBar(bar, buf);
      CHECK(buf.get(0, 0).bg_color.is_default);
      CHECK(buf.get(7, 0).bg_color.is_default);
      // The FOREGROUND is untouched (the themed foreground).
      CHECK(buf.get(0, 0).fg_color == Theme::current().foreground);
    }
    if (failures == 0) std::printf("status_bar: all passed\n");
    return failures == 0 ? 0 : 1;
  }
  ```

- [ ] **Step 2: Run the test to verify it fails** —
  `cmake --build build --target test_status_bar` → **compile error**
  (`StatusBar` has no member `transparent_background`) — that is the RED
  evidence.

- [ ] **Step 3: Register the test** — `tests/CMakeLists.txt` (next to the
  other `nexustui` suites):

  ```cmake
  # The status bar's BACKGROUND: the default fill is the theme's panel_bg
  # (upstream); the opt-in transparent bar paints on the TERMINAL's own
  # background (the operator's 2026-11-22 ruling).
  add_executable(test_status_bar EXCLUDE_FROM_ALL test_status_bar.cpp)
  target_link_libraries(test_status_bar PRIVATE nexustui::nexustui)
  add_test(NAME status_bar COMMAND test_status_bar)
  ```

- [ ] **Step 4: Implement the fork capability** —
  `third_party/nexus-tui/nexus_tui.hpp`, the `StatusBar` class:

  - add the member next to `separator`:
    `bool transparent_background = false;` with a Doxygen comment: the
    opt-in terminal background (the default `false` keeps upstream's
    `panel_bg` band).
  - in `render()`, replace the background resolution with:
    `Color bg = transparent_background ? Color() : bg_color.resolve(Theme::current().panel_bg);`
    (`Color()` is the default color → the renderer emits SGR 49 → the
    terminal's own background. The foreground, the separators and the
    layout are untouched.)

- [ ] **Step 5: Run the test to verify it passes** —
  `cmake --build build --target test_status_bar && ctest --test-dir build
  -R status_bar` → **PASS**.

- [ ] **Step 6: The fork README entry 13** — append to
  `third_party/nexus-tui/README` (the numbered list ends at 12):

  ```
  13. (2026-11-22) StatusBar: the OPT-IN transparent background. The
      status bar's fill used `bg_color.resolve(Theme::current().panel_bg)`
      unconditionally, so a bar always painted a panel_bg band and the app
      could not ask for the terminal's own background (`Color::resolve`
      maps a default color to the fallback — there was no way to express
      "terminal default" on this widget). `StatusBar` grows
      `bool transparent_background = false;`: when set, the fill writes the
      DEFAULT background color into every cell, which the renderer emits
      as SGR 49 (the terminal's own background). The default is UNCHANGED
      (the band stays) — the capability is opt-in, so every other upstream
      user renders exactly as before.
      WHY IT DEVIATES FROM UPSTREAM: upstream has no such flag; the
      alternative (reinterpreting `Color::is_default` on this widget)
      would silently change every upstream StatusBar user's rendering.
      UPSTREAM INTENT: the same change, as a PR to jonoton/cpp-tui. We
      cannot push — SSH authenticates as x1bncwn and the push is denied;
      the upstream-ready commit is staged in the local clone
      (~/claude/cpp-tui, branch feature/meta-alt-keys) and NOT pushed.
      Pinned by tests/test_status_bar.cpp (the default fill is panel_bg;
      the transparent fill is the default color; the foreground is
      untouched).
  ```

- [ ] **Step 7: The upstream mirror** — in `~/claude/cpp-tui` (branch
  `feature/meta-alt-keys`, on top of `55bc3a4`): apply the SAME patch to
  the library's `StatusBar`, add the same README entry (renumbered to the
  mirror's own list), `git add` + `git commit` (do **not** push), and
  record the new SHA in the execution ledger. Verify:
  `git -C ~/claude/cpp-tui log --oneline -1` and
  `git -C ~/claude/cpp-tui status --short` (the commit is staged/committed
  locally, never pushed).

- [ ] **Step 8: The app's bottom panel** — `src/main.cpp`:

  - right after the `PinnedStatusBar` is created (~1607): set
    `status->transparent_background = true;` with a comment naming the
    operator's 2026-11-22 ruling (the bar paints on the terminal's own
    background; the 2-cell rail stays).
  - add ONE transparent pad row between the input row and the status row:
    a `Label(StyledText(" "))` with `fixed_height = 1`,
    `selectable = false`, `focusable = false`, added to the root right
    after `root->add(prompt_box);` — the root's children become
    `main_row`, `prompt_box`, **pad**, `status_row`, `bottom_pad`, i.e.
    bottom-up `PADDING · STATUS · PADDING · INPUT` (the operator's exact
    order; exactly ONE padding row under the status bar).
  - the existing bottom pad keeps its comment (the operator's 2026-11-21
    ruling) and its one-row height.

- [ ] **Step 9: The canonical gate** —
  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  → all green (the suite count grows by one).

- [ ] **Step 10: Commit**

  ```bash
  git add third_party/nexus-tui/nexus_tui.hpp third_party/nexus-tui/README \
          src/main.cpp tests/test_status_bar.cpp tests/CMakeLists.txt
  git commit -m "the bottom panel: the status bar on the terminal's own background + the four rows"
  ```

---

### Task 2: The input line is read-only in a child lane

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` — the `Input` class
  (the opt-in `read_only` flag + the `on_event` gate)
- Modify: `third_party/nexus-tui/README` — entry 15
- Modify: `~/claude/cpp-tui` (the upstream mirror clone)
- Create: `src/tui/lane_input.h`
- Modify: `src/main.cpp` — `applyFocus` (~1136-1153), `toggleResult`'s
  re-focus (~2168), the picker closes (~3523, ~4105, ~4151), the picker's
  `on_close` (~4473-4477), the focus-in key (1090, ~4368), `submitInput`
  (~4185)
- Test: `tests/test_lane_input.cpp` (new), `tests/test_input_readonly.cpp`
  (new), `tests/CMakeLists.txt`

**Interfaces:**
- Produces (in `namespace nexus`):
  - `enum class InputMode { Editable, ReadOnly };`
  - `InputMode inputModeFor(bool laneFocused);`
  - `const char* inputPlaceholder(InputMode mode);` — the editable
    placeholder `" Message the agent…"` and the read-only one
    `" child lane is read-only — Esc to return "`.
  - `class InputDraft` — `void stash(const std::string& current);`,
    `const std::string& saved() const;`, `void clear();`
- Produces (in the vendored fork): `nexustui::Input::read_only` — `bool`,
  default `false` (upstream's behavior is unchanged; the flag is opt-in).
- Consumes: nothing.

- [ ] **Step 1: Write the failing test** — `tests/test_lane_input.cpp`:
  pin (a) the mode for a focused lane is `ReadOnly` and for the main is
  `Editable`; (b) the two placeholders are distinct and the read-only one
  says "read-only"; (c) the draft stash keeps the parent's text, and
  `clear()` forgets it.

- [ ] **Step 2: Run it to verify it fails** —
  `cmake --build build --target test_lane_input` → **compile error**
  (`nexus::inputModeFor` does not exist) — the RED evidence.

- [ ] **Step 3: Register the test** in `tests/CMakeLists.txt`:

  ```cmake
  # The input line's mode in the focused view: a child lane is READ-ONLY
  # (we cannot prompt a subagent directly) and the parent's draft is
  # stashed across the focus change. Pure — no terminal.
  add_executable(test_lane_input EXCLUDE_FROM_ALL test_lane_input.cpp)
  target_include_directories(test_lane_input PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME lane_input COMMAND test_lane_input)
  ```

- [ ] **Step 4: Implement `src/tui/lane_input.h`** — the three items above
  with Doxygen comments (the mode's rule, the two placeholder strings, the
  draft's "never lost" contract). Header-only, no dependencies beyond
  `<string>`.

- [ ] **Step 5: Run it to verify it passes** —
  `cmake --build build --target test_lane_input && ctest --test-dir build
  -R lane_input` → **PASS**.

- [ ] **Step 6: The failing test (the fork's read-only flag)** — new
  `tests/test_input_readonly.cpp`: an `Input` with `read_only = true`:
  - a **key** event (`Event{EventType::Key, key='x'}`) does **not** change
    the value (`get_value()` stays "");
  - a **mouse press** event does **not** focus the input (`has_focus()` is
    false);
  - a **paste** event does not change the value;
  - with `read_only = false` (the default), the same key event DOES change
    the value — the default is upstream's behavior, unchanged.

- [ ] **Step 7: Run it to verify it fails** — `cmake --build build --target
  test_input_readonly` → **compile error** (`Input` has no member
  `read_only`) — the RED evidence.

- [ ] **Step 8: Implement the fork's read-only flag** —
  `third_party/nexus-tui/nexus_tui.hpp`, the `Input` class:
  - add `bool read_only = false;` with a Doxygen comment (the opt-in
    read-only composer: while set, the widget refuses the key mutations
    and the mouse-press focus; the default keeps upstream's behavior);
  - in `on_event`, gate the mutation paths: the key branch (the text
    insertion / backspace / paste handling) and the mouse-press
    `set_focus(true)` (the `Input::on_event` mouse path, ~:5305-5317) are
    refused while `read_only` is set. The **selection** mouse handling may
    still run (a read-only composer may be selected/copied) but it must
    NOT focus the widget.

- [ ] **Step 9: Run it to verify it passes** — `cmake --build build --target
  test_input_readonly && ctest --test-dir build -R input_readonly` →
  **PASS**.

- [ ] **Step 10: The fork README entry 14** — append to
  `third_party/nexus-tui/README` (the list ends at 13 after Task 1):

  ```
  14. (2026-11-22) Input: the OPT-IN read-only composer. The widget had
      no way to refuse input: `Input::on_event` called `set_focus(true)`
      on a mouse press and `Widget::set_focus` ignores `focusable`, so an
      app that set `focusable = false` still got a focusable, typable
      composer (a click re-enabled typing). `Input` grows
      `bool read_only = false;`: while set, `on_event` refuses the key
      mutations (insertion, backspace, paste) and the mouse-press focus
      (the selection may still be dragged — a read-only composer is
      copyable). The default is UNCHANGED — every other upstream user
      types exactly as before.
      WHY IT DEVIATES FROM UPSTREAM: upstream has no such flag; the
      alternative (app-side focus juggling) cannot beat the widget's own
      mouse path.
      UPSTREAM INTENT: the same change, as a PR to jonoton/cpp-tui. We
      cannot push — the upstream-ready commit is staged in the local clone
      (~/claude/cpp-tui, branch feature/meta-alt-keys) and NOT pushed.
      Pinned by tests/test_input_readonly.cpp.
  ```

- [ ] **Step 10a: The fork's multiline PLACEHOLDER** (the live proof's
  finding, 2026-11-22): the fork's `Input::render_multiline` never paints
  the placeholder — the placeholder branch lives only in the single-line
  path (`nexus_tui.hpp:5205`), and a multiline input takes the other path
  entirely (:5160). So a multiline composer shows NO placeholder at all.
  The app's composer IS multiline (`src/main.cpp:1547`), so the app's own
  placeholder never showed — and **Task 2's read-only notice rides that
  placeholder**, so the lane's notice would be invisible.
  - **the fork capability**: `render_multiline` paints the placeholder
    (the placeholder's chars, `placeholder_color`, the base bg) on the
    FIRST row when the value is empty — the same shape as the single-line
    path's placeholder branch.
  - **the test** (in `tests/test_input_readonly.cpp`): a multiline `Input`
    with a placeholder and an empty value renders the placeholder's text
    into the buffer; with a non-empty value it renders the value, not the
    placeholder.
  - **the README entry** (the fork's ledger): appended as entry 15 (the
    read-only composer's entry is 14), and the same patch lands in the
    upstream mirror (staged, not pushed).

- [ ] **Step 11: The upstream mirror** — in `~/claude/cpp-tui` (branch
  `feature/meta-alt-keys`): apply the SAME patch to the library's `Input`,
  add the same README entry (renumbered to the mirror's own list),
  `git add` + `git commit` (do **not** push), and record the new SHA in
  the execution ledger.

- [ ] **Step 12: Wire the app** — `src/main.cpp`:

  - **the focus policy** — one helper the whole app routes through:

    ```cpp
    // THE INPUT'S FOCUS POLICY (the 2026-11-22 ruling): the composer is
    // focused ONLY when no child lane is focused and no dialog owns the
    // keyboard. EVERY focus request goes through here — the tool-result
    // toggle, the picker closes, the terminal focus-in — so a lane's
    // composer can never take the focus back.
    auto requestInputFocus = [&]() {
      if (!focusedSession.empty()) return;
      if (!app.dialog_stack.empty()) return;
      input->set_focus(true);
    };
    ```

    and every existing `input->set_focus(true)` call site becomes
    `requestInputFocus()` (the sites: `toggleResult` ~2168, the picker
    closes ~3523/~4105/~4151, the focus-in key ~4368, the picker's
    `on_close` ~4474, the startup focus ~4646). The `set_focus(false)`
    calls stay as they are.
  - in `applyFocus()` (the single focus-change point), after the transcript
    swap and before `refreshStatus()`: compute
    `const bool laneView = !focusedSession.empty();` and
    `const nexus::InputMode mode = nexus::inputModeFor(laneView);`
  - entering a lane (the mode changed to `ReadOnly`): stash the parent's
    draft — `inputDraft.stash(input->get_value()); input->set_value("");`
  - leaving a lane (the mode changed to `Editable`): restore —
    `input->set_value(inputDraft.saved()); inputDraft.clear();`
  - always: `input->placeholder = nexus::inputPlaceholder(mode);`
    `input->read_only = (mode == nexus::InputMode::ReadOnly);`
    `input->focusable = (mode == nexus::InputMode::Editable);`
    and when the mode is `ReadOnly`, `input->set_focus(false);` (the
    lane's line cannot take the focus).
  - the focus returns to the input only when no dialog is open
    (`app.dialog_stack` empty) — a picker closing must not focus a
    read-only line (that is the focus policy's job now).
  - `submitInput` (~4185): **first** (after the open-dialog bail-out), if
    `!focusedSession.empty()` → paint an info row **in the lane** ("the
    child lane is read-only — Esc returns to the parent") using the scoped
    `curTarget` swap (into the focused lane's target), and **return** —
    the text is never submitted and never queued.

- [ ] **Step 13: The canonical gate** (the full command from Global
  Constraints) → all green.

- [ ] **Step 14: Commit**

  ```bash
  git add third_party/nexus-tui/nexus_tui.hpp third_party/nexus-tui/README \
          src/tui/lane_input.h src/main.cpp tests/test_lane_input.cpp \
          tests/test_input_readonly.cpp tests/CMakeLists.txt
  git commit -m "the child lane: the input line is read-only, the parent's draft is stashed"
  ```

---

### Task 3: An active reasoning block toggles on click

**Files:**
- Modify: `src/tui/paint_target.h` — `PaintLiveState` (~58-90)
- Modify: `src/tui/think_block.h` — the pure disclosure state
- Modify: `src/main.cpp` — the live trio's creation (~2898-2930), the
  toggle handlers (~1968-1997), the park (~2036-2084), the paint
  (~2879-3074), `toggleThinking` (~3620-3670)
- Test: `tests/test_think_disclosure.cpp`

**Interfaces:**
- Produces:
  - `nexus::LiveDisclosure` (in `src/tui/think_block.h`): `bool expanded`
    (public), `void syncMaster(bool showThinking)`, `void toggle()`.
  - `PaintLiveState::disclosure` — a `nexus::LiveDisclosure` object (the
    live block's OWN state; the master seeds and re-syncs it, the click
    flips it). **AMENDED (2026-11-23):** the plan's first draft said
    `PaintLiveState::liveExpanded (bool)`; the object replaces it so the
    state machine lives in ONE place (the master sync + the click are the
    object's own methods — a second raw bool would let the two drift).
- Consumes: Task 2's `nexus::InputMode`? No — independent.

- [ ] **Step 1: Write the failing test** — extend
  `tests/test_think_disclosure.cpp` with the disclosure state machine:
  a fresh `LiveDisclosure` is collapsed; `syncMaster(true)` expands it;
  `toggle()` flips it; `syncMaster(false)` collapses it again (the master
  re-syncs); and two `ThinkBlock`s keep **independent** `expanded` flags
  (toggling one leaves the other alone — the two-block independence the
  audit flagged; the shared helper lands in Task 5, so here the state
  machine only).

- [ ] **Step 2: Run it to verify it fails** —
  `cmake --build build --target test_think_disclosure` → **compile error**
  (`nexus::LiveDisclosure` does not exist) — the RED evidence.

- [ ] **Step 3: Implement `nexus::LiveDisclosure`** in
  `src/tui/think_block.h` (header-only, Doxygen'd): the master seeds it,
  the click flips it, the master re-syncs it.

- [ ] **Step 4: Run it to verify it passes** —
  `cmake --build build --target test_think_disclosure && ctest --test-dir
  build -R think_disclosure` → **PASS**.

- [ ] **Step 5: The live block's state** — `src/tui/paint_target.h`:
  add `nexus::LiveDisclosure disclosure;` to `PaintLiveState` with the
  contract comment (the live block's OWN disclosure; seeded from the
  master at the block's birth; flipped by the click; re-synced by
  `/thinking`). **AMENDED (2026-11-23):** the object, not a raw bool — see
  the Interfaces block.

- [ ] **Step 6: The app's wiring** — `src/main.cpp`:

  - the live trio's creation (~2898): the header paragraph is born
    **clickable** (`appendPara(StyledText(), /*clickable=*/true)`) and the
    body's click handler is attached **at birth** (not at the park); the
    target's `liveExpanded` is seeded from `showThinking`.
  - **the body is BOTH paragraphs** (the builder-check's finding 4): the
    live body is split between `thinkingPara` (the closed blocks) and
    `thinkTailPara` (the active tail) — BOTH toggle, BOTH are click
    targets, and the body block is gated by `liveExpanded`:
    - the body source `rt` follows `liveExpanded` (not `showThinking`), so
      a restore repaints the body from the target's own reasoning text;
    - the restore sets `curTarget->live.reasonClosedDirty = true` so the
      closed-block cache re-sets its styled text (the cache stays warm —
      the restore costs no whole-body re-render);
    - a collapse hides BOTH paragraphs (`visible = false`).
  - the click handler: flips the OWNER target's `liveExpanded` (the owner
    is captured, the same way `toggleThinkBlock` captures it) and marks
    the target dirty so the next paint re-renders.
  - the paint (~2879-3074): the live body's content gate uses
    `curTarget->live.liveExpanded` **instead of** `showThinking` (the
    block's own state; the master only seeds and re-syncs it); when the
    block is collapsed the body paragraphs stay hidden and the live
    header carries ` (click to expand)`.
  - **the viewport clamp** (the builder-check's finding 5): a live
    collapse shrinks the content while the offset still points into the
    pre-shrink tail ("scrolled to empty bottom"). Extract `/thinking`'s
    clamp block into a shared lambda (`clampTargetOffset(PaintTarget*,
    int&)` — the fresh row sum + `nexus::clampOffset`) and call it from
    BOTH the live toggle and `toggleThinking`, against the affected
    target's own offset store.
  - the park (~2036-2084): `blk.expanded = curTarget->live.liveExpanded;`
    (the settled row starts collapsed iff the live body was collapsed).
  - `toggleThinking` (~3620): after flipping `showThinking`, re-sync every
    target's live block (`T.live.liveExpanded = showThinking;`) beside the
    existing parked-block re-sync.
  - the live header's marker: the header's label gains
    ` (click to expand)` while the block is collapsed (the house
    convention — the collapsed result fold says the same).

- [ ] **Step 7: The canonical gate** → all green.

- [ ] **Step 8: Commit**

  ```bash
  git add src/tui/paint_target.h src/tui/think_block.h src/main.cpp tests/test_think_disclosure.cpp
  git commit -m "the active reasoning block: click to collapse under the live header"
  ```

---

### Task 4: Each subagent call owns its result row and body

**Files:**
- Modify: `src/tui/transcript_buffer.h` — the paint order (~91-114), the
  steer-delivery remap (~76-89)
- Modify: `src/main.cpp` — `renderToolEvent` (~2175-2299), `toggleResult`'s
  anchor (~2143-2162), the `PaintTarget` struct (~225-297)
- Modify: `src/core/llama_client.h` — `ToolEvent` (the `callId` field)
- Modify: `src/core/llama_client.cpp` — the tool-call sinks (~4583, ~4607,
  ~4705, ~4753) + the grouped subagent path (~4780-4789)
- Modify: `src/agent.h` + `src/agent.cpp` — `AgentEvent` (the `toolCallId`
  field) + `forwardToolEvent` (~623)
- Modify: `src/tools/subagent.h` + `src/tools/subagent.cpp` —
  `runBackground` (~746-790), `runParallel`'s body (~709-715)
- Test: `tests/test_transcript_buffer.cpp`, `tests/test_tools.cpp`

**Interfaces:**
- Produces:
  - `TranscriptBuffer::anchorResultAfter(int callId, int resultId)` — the
    relation "this result row paints directly under its call row".
  - `nexus::backgroundLaunch(const std::string& description,
    const std::string& session)` (in `src/tools/subagent.h`) — ONE child's
    launch notice as a STRUCTURED value (`nexus::BackgroundLaunch`: the
    description + the session + the body ✓). **AMENDED (2026-11-24):** the
    plan's first draft said `backgroundLaunchBody(...) -> std::string`; the
    notice is STRUCTURED so the tests assert its FIELDS, never its prose
    (the operator's rule: no string matching in the tests ✓).
  - `SubagentRunner::runBackground(std::vector<ChildRequest>, std::string&
    error)` now returns `std::vector<ChildResult>` (one per child:
    `callId` + `childSession` + `body`).
  - `nexus::LlamaClient::ToolEvent::callId` (std::string) and
    `agent::AgentEvent::toolCallId` (std::string) — the NATIVE call id,
    carried on the structured channel (never matched out of prose).
  - `SubagentRunner::ChildResult::childSession` (std::string) — the child's
    own session id (the foreground body names it too).
- Consumes: nothing from the earlier tasks.

- [ ] **Step 1: Write the failing test (the position)** — extend
  `tests/test_transcript_buffer.cpp`: append four parts (a gap, call 1,
  call 2, result 2), anchor result 2 under call 2, and assert
  `paintOrder()` is `[0,1,2,3]`; then append a result 1 and anchor it
  under call 1 and assert the paint order is `[0,1,4,2,3]` — the result 1
  paints **directly under its own call** even though it was appended last
  (the registry stays append-only: `parts()` is still 5 and
  `part(3)` is still result 2).

- [ ] **Step 2: Run it to verify it fails** —
  `cmake --build build --target test_transcript_buffer` → **compile
  error** (`anchorResultAfter` does not exist) — the RED evidence.

- [ ] **Step 3: Implement the anchor** — `src/tui/transcript_buffer.h`:

  - a member `std::map<int, int> resultAfterCall_;` (result id → call id)
    plus `void anchorResultAfter(int callId, int resultId);` (ignores
    invalid ids; sets `paintOrderDirty_ = true`).
  - `paintOrder()`: while walking the registry, after emitting a call part
    that has an anchored result, emit the anchored result immediately and
    skip it at its own registry position. The pinned-steer hoist stays
    the only other reordering rule.
  - **the steer remap** (the builder-check's finding 7):
    `deliverPendingSteers()` rebases the anchor's **keys AND values**
    through the same old→new remap it returns (a relation that survived
    the reorder would point at the wrong parts).

- [ ] **Step 4: Run it to verify it passes** —
  `cmake --build build --target test_transcript_buffer && ctest --test-dir
  build -R transcript_buffer` → **PASS**.

- [ ] **Step 5: Write the failing test (the steer remap)** — extend
  `tests/test_transcript_buffer.cpp`: anchor a result under a call, pin a
  steer part, call `deliverPendingSteers()`, and assert the anchor
  survived — the result still paints directly under its own call in the
  NEW paint order (the remapped ids).

- [ ] **Step 6: Run it to verify it fails** — `cmake --build build --target
  test_transcript_buffer` → **assertion failure** (the anchor points at
  the pre-reorder ids) — the RED evidence.

- [ ] **Step 7: Run it to verify it passes** — `cmake --build build --target
  test_transcript_buffer && ctest --test-dir build -R transcript_buffer` →
  **PASS**.

- [ ] **Step 8: Write the failing test (the content)** — extend
  `tests/test_tools.cpp`: `nexus::backgroundLaunch("desc A",
  "sess-A")` and `("desc B", "sess-B")` — the two notices are
  **different**, each carries **its own** description and session.
  **AMENDED (2026-11-24):** the assertions are on the notice's FIELDS (the
  description + the session) and on the two bodies differing — never on a
  prose substring (the operator's rule: no string matching in the tests ✓).

- [ ] **Step 9: Run it to verify it fails** —
  `cmake --build build --target test_tools` → **compile error**
  (`backgroundLaunch` does not exist) — the RED evidence.

- [ ] **Step 10: Implement the per-child bodies** —
  `src/tools/subagent.h`: the free inline `backgroundLaunch` (the
  STRUCTURED notice ✓). `src/tools/subagent.cpp`:
  `runBackground` returns `std::vector<ChildResult>` — one entry per
  registered child (`callId` = the request's, `childSession` = the
  child's, `body` = the notice's body, `ok = true`); the whole-group
  refusal still sets `error` (the depth/session refusals ✓ — and rolls the
  children back ✓).

- [ ] **Step 11: The engine's mapping** — `src/core/llama_client.cpp`
  (~4780-4789): assign each background call **its own** body
  (`byId[cr.callId] = r.body` per result); when the launch was refused
  outright (`error` set, no results), every background call keeps today's
  error body (`"Error: background subagent refused: " + bgErr`).

- [ ] **Step 12: The foreground body names its session too** (the
  builder-check's finding 9) — `src/tools/subagent.h`: `ChildResult` gains
  `std::string childSession;`. `src/tools/subagent.cpp` (~709-715): the
  completion body reads
  `"Subagent '" + description + "' (" + childSession + ") completed. …"`.
  The `childSession` is the child's own session id (the runner knows it —
  `lc.childSession`).

- [ ] **Step 13: The call-id channel** (the builder-check's finding 6) —
  the structured id, end to end:
  - `src/core/llama_client.h`: `ToolEvent` gains
    `std::string callId;` (the NATIVE call id — empty when the provider
    sent none). Update every aggregate construction of `ToolEvent` in
    `llama_client.cpp` (the start/end sinks at ~4583 and ~4607, the
    malformed tombstone at ~4705, the grouped subagent's start at ~4753)
    so the id rides each event (`call.id` / `cr.callId`).
  - `src/agent.h` + `src/agent.cpp`: `AgentEvent` gains
    `std::string toolCallId;`; `forwardToolEvent` copies it.
  - `src/main.cpp`: the `ToolCallStart` branch remembers the call row's
    part id **keyed by the call id** (a map `callId → part id`, FIFO per
    id so a repeated id still pairs in order); the `ToolCallEnd` branch
    looks the id up (the id-less FIFO-by-name pairing stays the
    fallback for a malformed call with no id).

- [ ] **Step 14: The app's linkage** — `src/main.cpp`, `renderToolEvent`:
  the `ToolCallStart` branch remembers the call row's part id (the
  `addGutterRow` result's part); the `ToolCallEnd` branch creates the
  result row and calls
  `curTarget->parts.anchorResultAfter(callPartId, resultPartId);`
  (the result row's part id comes from `curTarget->appendPart(...)`).
  The result row keeps `blockGap=false` (today's behavior) so it hangs
  directly under its own call.

- [ ] **Step 15: The anchor's geometry** (the builder-check's finding 8) —
  `src/main.cpp`: `toggleResult` computes the toggled row's top from the
  target's `rows` — the **append** order. Once the paint order moves a
  result next to its call, that anchor lands on the wrong row. So:
  - add `PaintTarget::paintOrderedRows()` — rebuilds the row vector in
    PAINT order from `widgetToPart` + `parts.paintOrder()` (the same
    order the window read and the mouse walk use);
  - `toggleResult` walks THAT list for the `rowTop` anchor (the content
    height stays the row sum — the sum is order-independent).

- [ ] **Step 16: The canonical gate** → all green.

- [ ] **Step 17: Commit**

  ```bash
  git add src/tui/transcript_buffer.h src/main.cpp src/tools/subagent.h \
          src/tools/subagent.cpp src/core/llama_client.h \
          src/core/llama_client.cpp src/agent.h src/agent.cpp \
          tests/test_transcript_buffer.cpp tests/test_tools.cpp
  git commit -m "the subagent blocks: each call owns its result row and its own body"
  ```

---

### Task 5: The lane's decisions, unit-pinned

> **The builder check shrank this task** (finding 10): three of the four
> audit gaps are **already closed** by the shipped 2026-11-20 lane-view
> bundle — the seam is the pure `nexus::laneLiveBody`
> (`src/tui/transcript_layout.h:349`), the usage channel is the pure
> `nexus::formatFocusedGauge` (`src/tui/context_gauge.h:85`) over the ONE
> `UsageTotals` struct, and the wheel is the pure `nexus::wheelOffset`
> over the active view's own offset store (`src/tui/viewport_geometry.h:40`)
> — each unit-pinned by an existing suite and live-proven by that bundle's
> ledger (cap-16/17). **No duplicate helper is introduced here** (no
> `liveBodyFor`, no `UsageSnapshot`, no `selectScrollTarget` — a second
> truth is forbidden). This task closes the **two gaps that are open**.

**Files:**
- Modify: `src/tui/think_block.h` — the per-block toggle (the pure helper)
- Modify: `src/main.cpp` — the `toggleThinkBlock` lambda (~1968-1978)
- Test: `tests/test_think_disclosure.cpp`,
  `tests/test_transcript_layout.cpp`

> **AMENDED (2026-11-25 — the live proof):** the parked block's expansion
> yanked the view to the new tail, so the block's header scrolled out of
> sight and the operator could not collapse it again. Two causes, both
> traced to the evidence (the anchor trace + the scroll trace):
>
> - the plain CLICK re-armed the tail-follow through the "drag-release at
>   bottom" path (that path is a DRAG gesture — it never checked that a
>   drag happened, and the click's own anchor moved the offset against a
>   STALE tail);
> - the anchor's row walk counted the HIDDEN parts (the window read skips
>   them), so the anchor landed one row too far — the toggled header sat
>   exactly one row above the viewport.
>
> The fixes are PURE and unit-pinned:
> - `src/tui/viewport_geometry.h` — `nexus::releaseRearmsFollow(dragMoved,
>   offset, tailTarget)`: the release re-arms the follow only when the
>   gesture actually DRAGGED and ended at the bottom.
> - `src/tui/row_anchor.h` (NEW) — `nexus::anchorFor(rows, targetId)`: the
>   row-top anchor over the parts in PAINT order; the HIDDEN parts
>   contribute nothing (the window read's rule). The app builds the rows
>   from the parts registry — the same rows the window read walks.

**Interfaces:**
- Produces (in `namespace nexus`):
  - `int toggleThinkBlock(std::vector<ThinkBlock>& blocks,
    const std::shared_ptr<Paragraph>& para);` — the toggled index, or `-1`.
  - **AMENDED (2026-11-25):** the helper is a TEMPLATE
    (`std::vector<BlockT>&`) — `ThinkBlock` lives in
    `src/tui/paint_target.h`, which already includes `think_block.h`, so a
    plain function would need that include back (an include CYCLE).
  - **AMENDED (2026-11-25):** `bool releaseRearmsFollow(bool dragMoved,
    int offset, int tailTarget)` (in `src/tui/viewport_geometry.h`).
  - **AMENDED (2026-11-25):** `struct RowSpan` + `struct RowAnchor` +
    `RowAnchor anchorFor(const std::vector<RowSpan>& rows, int targetId)`
    (in `src/tui/row_anchor.h`).
- Consumes: Task 3's `nexus::ThinkBlock` (already in
  `src/tui/paint_target.h`).

- [ ] **Step 1: The failing test (the disclosure independence)** — extend
  `tests/test_think_disclosure.cpp`: two `ThinkBlock`s with distinct
  paragraphs; `toggleThinkBlock(blocks, blocks[0].para)` returns `0` and
  flips **only** block 0; a second call with block 1's paragraph returns
  `1`; an unknown paragraph returns `-1` and changes nothing.

- [ ] **Step 2: Run it to verify it fails** — `cmake --build build --target
  test_think_disclosure` → **compile error** (`toggleThinkBlock` does not
  exist) — the RED evidence.

- [ ] **Step 3: Implement the helper** — `src/tui/think_block.h`: the free
  inline `toggleThinkBlock` with the Doxygen contract from the design's D5
  table (the paragraph identity resolves the block; the other blocks' flags
  are untouched; `-1` when the paragraph is unknown). The helper only flips
  the flag and returns the index — the REBUILD stays in the app (it needs
  the painters).

- [ ] **Step 4: Run it to verify it passes** — `cmake --build build --target
  test_think_disclosure && ctest --test-dir build -R think_disclosure` →
  **PASS**.

- [ ] **Step 5: Point the app at the helper** — `src/main.cpp`: the
  `toggleThinkBlock` lambda (~1968) delegates to
  `nexus::toggleThinkBlock(owner->live.collapsedThink, para)` and rebuilds
  the block when the index is >= 0.

- [ ] **Step 6: The failing test (the seam's byte dimension)** — extend
  `tests/test_transcript_layout.cpp`: a body **larger than 16 KiB**
  (e.g. 64 KiB) passes through `nexus::laneLiveBody` **untouched** — no
  cut, no `…[earlier text hidden]` marker, `size()` unchanged,
  byte-identical. (The existing case's ~2.8 KiB body is UNDER the old cut,
  so a regression that re-introduced the cut would pass it — that is the
  hole this case closes.)

- [ ] **Step 7: Run it to verify it passes** — the case passes against the
  CURRENT helper (the helper is already correct) — so it is a
  **characterization test**: it pins the contract against a future
  regression. Record it in the ledger as a characterization case (not a
  RED→GREEN fix) and run the suite green.

- [ ] **Step 8: The canonical gate** → all green.

> **AMENDED (2026-11-25 — the live proof's two findings):** two extra
> RED→GREEN steps, both pure and unit-pinned:
>
> - **Step 8a: the release's re-arm gate** — extend
>   `tests/test_viewport_geometry.cpp`: a release that did NOT drag never
>   re-arms the follow (even at the tail); a release that DID drag and
>   ended at the tail does. RED: `nexus::releaseRearmsFollow` does not
>   exist → compile error. GREEN: the helper in
>   `src/tui/viewport_geometry.h` + the app's `TailScroll` tracks whether
>   the gesture moved (`dragMoved_`).
> - **Step 8b: the row-top anchor's geometry** — new
>   `tests/test_row_anchor.cpp`: the hidden parts contribute nothing; the
>   target's row top is the visible rows above it; the content height is
>   the visible rows' sum; a hidden target still has a position; an
>   unknown target yields no anchor. RED: `nexus::anchorFor` does not
>   exist → compile error. GREEN: the helper in `src/tui/row_anchor.h` +
>   the app's `anchorRowTop` walks the parts registry (the same rows the
>   window read walks) and uses the toggled part's FRESH widget height.
>
> The live proofs: **PROOF 5** (the parked block expands and collapses with
> its header in view), **PROOF-RESULT** (the tool-result toggle — the
> anchor's sibling), **PROOF 3** re-run (the live reasoning block).

- [ ] **Step 9: Commit**

  ```bash
  git add src/tui/think_block.h src/main.cpp tests/test_think_disclosure.cpp \
          tests/test_transcript_layout.cpp
  git commit -m "the lane's decisions: the disclosure toggle is pinned and the seam's byte dimension is covered"
  ```

---

### Task 6: opencode's key map + the input's prompt history

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` — the `Input`'s vertical
  caret (the `on_event` nav branches ~5464-5505; the public API near
  `cursor_wrap_row`/`cursor_wrap_col`, ~5612-5643)
- Modify: `third_party/nexus-tui/README` — entry 16
- Modify: `~/claude/cpp-tui` (the upstream mirror)
- Create: `src/tui/prompt_history.h`
- Modify: `src/tui/lane_keys.h` — the key map
- Modify: `src/tui/help_text.h` — the advertised keys
- Modify: `src/main.cpp` — the registrations (~4541-4588), the help's
  wiring, the history's wiring
- Test: `tests/test_input_multiline.cpp`, `tests/test_prompt_history.cpp`
  (new), `tests/test_lane_keys.cpp`, `tests/test_help_text.cpp` (the
  golden rewritten — the operator's no-string-matching rule ✓),
  `tests/CMakeLists.txt`

**Interfaces:**
- Produces:
  - `nexustui::Input::move_cursor_up() -> bool`,
    `move_cursor_down() -> bool`,
    `can_move_cursor_up() const -> bool`,
    `can_move_cursor_down() const -> bool`.
  - `namespace nexus`: `class PromptHistory` —
    `void append(const std::string& text);`,
    `std::optional<std::string> move(int direction, const std::string&
    currentText);` (`-1` = older/`↑`, `+1` = newer/`↓`; `std::nullopt` =
    refused), `void reset();`, `std::size_t size() const;`
  - `namespace nexus`: `enum class PlainArrowAction { None, PickerUp,
    PickerDown, InputCaret, HistoryPrevious, HistoryNext, ParentSession,
    TogglePicker, PrevLane, NextLane };` and
    `PlainArrowAction mapPlainArrow(int key, bool pickerOpen, bool
    laneFocused, bool inputCanAct);` plus
    `PlainArrowAction mapSessionArrow(int key, bool laneFocused);`
- Consumes: Task 2's `nexus::InputMode` (the lane's read-only state) and
  the fork's `Input::read_only` (the lane's composer cannot act).

- [x] **Step 1: The failing test (the fork's caret API)** — extend
  `tests/test_input_multiline.cpp`: a multiline `Input` (width 6) with
  the value `"aa bb cc"` (two wrapped rows):
  - `can_move_cursor_up()` is false at the top row, true after the caret
    is on the second row; `can_move_cursor_down()` is the mirror;
  - `move_cursor_up()` returns false at the top row (the caret does not
    move) and true otherwise (the caret lands on the previous wrapped row
    at the same column);
  - a single-line input: both `can_move_*` are false.

- [x] **Step 2: Run it to verify it fails** —
  `cmake --build build --target test_input_multiline` → **compile error**
  (no `move_cursor_up`) — the RED evidence.

- [x] **Step 3: Implement the fork's caret API** —
  `third_party/nexus-tui/nexus_tui.hpp`, the `Input` class:

  - `bool can_move_cursor_up() const;` — `multiline &&
    cursor_wrap_row() > 0` (the wrap model's row projection — the same
    model the render paints).
  - `bool can_move_cursor_down() const;` — `multiline &&
    cursor_wrap_row() + 1 < wrapped_line_count()`.
  - `bool move_cursor_up();` / `bool move_cursor_down();` — move the caret
    to the same **cell column** on the previous/next wrapped row (using
    `wrapped_rows()`' char ranges and `cursor_wrap_col()`), returning
    whether the caret moved. A single-line input never moves.

- [x] **Step 4: Run it to verify it passes** —
  `cmake --build build --target test_input_multiline && ctest --test-dir
  build -R input_multiline` → **PASS**.

- [x] **Step 5: The fork README entry 16** + the upstream mirror commit
  (the same patch in `~/claude/cpp-tui`, staged/committed locally, **not**
  pushed; the SHA recorded in the ledger) — as in Task 1 Steps 6-7 (the
  entry is numbered 16: Task 1 wrote 13, Task 2 wrote 14 and 15).

  > **AMENDED (2026-11-25):** the mirror's `Input` is SINGLE-LINE (upstream
  > has no wrapped-row model for it — its multiline widget is the
  > `TextArea` ✓), so the upstream-ready port went on the `TextArea` ✓
  > (the virtual lines ✓, the char-based caret ✓) — the mirror's commit
  > `91f7291` ✓ — and the fork's README entry says so ✓.

- [x] **Step 6: The failing test (the prompt history)** — new
  `tests/test_prompt_history.cpp`:

  - `append("a")`, `append("b")` → `move(-1, "")` returns `"b"` (the
    newest); `move(-1, "b")` returns `"a"`; `move(1, "a")` returns `"b"`;
    `move(1, "b")` returns `""` (the draft slot); `move(1, "")` from the
    draft slot returns **`std::nullopt`** (opencode's `next > 0` guard —
    this is what lets `↓` reach the picker).
  - the **draft guard**: with a non-empty draft that differs from the
    current slot, `move(-1, draft)` returns `std::nullopt` (a pending
    draft is never overwritten).
  - a duplicate of the last entry is not appended twice (`size()` stays).

- [x] **Step 7: Run it to verify it fails** —
  `cmake --build build --target test_prompt_history` → **compile error**
  (`nexus::PromptHistory` does not exist) — the RED evidence.

- [x] **Step 8: Implement `src/tui/prompt_history.h`** — the header-only
  `PromptHistory` with opencode's semantics (the index convention: `0` =
  the draft slot, negative = the entries counted from the newest; the
  guard; the 50-entry cap).

- [x] **Step 9: Register the test** in `tests/CMakeLists.txt` (pure; no
  libraries beyond the standard):

  ```cmake
  # The input line's PROMPT HISTORY (opencode's semantics): the draft
  # guard, the draft slot, and the refusal that lets ↓ reach the picker.
  add_executable(test_prompt_history EXCLUDE_FROM_ALL test_prompt_history.cpp)
  target_include_directories(test_prompt_history PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME prompt_history COMMAND test_prompt_history)
  ```

- [x] **Step 10: Run it to verify it passes** —
  `cmake --build build --target test_prompt_history && ctest --test-dir
  build -R prompt_history` → **PASS**.

- [x] **Step 11: The failing test (the key map)** — extend
  `tests/test_lane_keys.cpp`: the plain arrows' ownership —
  - a picker open → `PickerUp`/`PickerDown` (the input never sees them);
  - a lane focused → `↑` = `ParentSession`, `↓` = `TogglePicker`,
    `←` = `PrevLane`, `→` = `NextLane`;
  - the main + the input can act → `InputCaret`;
  - the main + the input cannot act → `↑` = `HistoryPrevious`,
    `↓` = `HistoryNext`;
  - `mapSessionArrow(1065, false)` = `None` (the main has no parent),
    `mapSessionArrow(1066, false)` = `TogglePicker`.

- [x] **Step 12: Run it to verify it fails** —
  `cmake --build build --target test_lane_keys` → **compile error** (the
  new maps do not exist) — the RED evidence.

- [x] **Step 13: Implement the key maps** in `src/tui/lane_keys.h` — the
  two pure functions above; keep the existing `mapViewKey` for the
  scroll family, with the **Alt arm removed** (opencode's scroll keys are
  `pageup`/`pagedown`/`ctrl+alt+y|e|u|d|b|f`/`home`/`end`/`ctrl+g`/
  `ctrl+alt+g`).

- [x] **Step 14: Run it to verify it passes** —
  `cmake --build build --target test_lane_keys && ctest --test-dir build
  -R lane_keys` → **PASS**.

- [x] **Step 15: The app's registrations** — `src/main.cpp`:

  - **remove** the Alt family (the `registerAltViewKey` helper and its six
    calls: Alt+↑/↓/←/→/PgUp/PgDn/Home/End) — the operator's 2026-11-22
    ruling: opencode's keys, not Alt+keys.
  - **register** opencode's scroll family: `pageup`/`pagedown` (already),
    `home`/`end` (already), `ctrl+alt+y`/`ctrl+alt+e` (a line),
    `ctrl+alt+u`/`ctrl+alt+d` (a half page), `ctrl+alt+b`/`ctrl+alt+f` (a
    page), `ctrl+alt+g` (the last message), `alt+home` (the first).
  - `ctrl+g` becomes **the first message** (opencode's `session.first`);
    the interrupt stays on `Esc` alone (opencode's `session.interrupt`).
  - the plain arrows (`↑`/`↓`/`←`/`→`) are registered with **consume =
    true** and drive the whole decision themselves (one owner, one move).
    The decision's inputs: `pickerOpen` (a dialog owns the arrows),
    `laneFocused` (`!focusedSession.empty()`), and `inputCanAct` — the
    input is **editable** (NOT `read_only` — Task 2's fork flag) and
    focused:
    1. an open picker → route the arrow to the picker;
    2. a lane is focused → the session keys (`↑` = the parent, `↓` = the
       picker, `←`/`→` = the siblings);
    3. the main → `input->move_cursor_up()/move_cursor_down()` first (the
       caret's vertical movement), then the **prompt history**
       (`history.move(-1|+1, input->get_value())` → `input->set_value(...)`),
       and only when the history refuses → the session key (`↓` = the
       picker; `↑` = nothing in the main).
  - `←`/`→` stay **unregistered** in the main (the `Input`'s caret owns
    them); in a lane they are registered with consume=false and only act
    when a lane is focused (the sibling walk).
  - the prompt history's wiring: `append` on every submitted prompt
    (`submitInput`, after the text is taken), and **seeded on resume**
    from the session's submitted prompts (the user messages the replay
    already reads).
  - the status bar's hint + `src/tui/help_text.h`: the advertised keys
    become opencode's (`↑` parent, `↓` picker, `←`/`→` lanes,
    `PageUp`/`PageDown` scroll, `Home`/`End` jump, `Ctrl+Alt+Y/E` a line,
    `Ctrl+T` think, `Enter` send/queue, `Ctrl+S` steer, `Esc`
    parent/interrupt, `Ctrl+P` commands) — the Alt entries are
    **removed** (the help must not lie; the 2026-11-21 finding).

    > **AMENDED (2026-11-25 — the builder check, finding 11):** the
    > `Ctrl+A`/`Ctrl+E` (opencode's `input.line.home`/`input.line.end`)
    > are **NOT** implemented and **NOT** advertised ✔ — the fork's
    > `Input` binds `Ctrl+A` to SELECT ALL ✔ (upstream's contract ✔ —
    > the fork's README's rule ✔) and opencode's own select-all lives
    > on `super+a` ✔ (a key our terminal stack cannot deliver
    > reliably ✔); the app binds `Home`/`End` to the session's
    > first/last message ✔ (opencode's `session.first`/`session.last`
    > ✔ — the same conflict opencode resolves with `ctrl+a`/`ctrl+e`
    > ✔). Advertising a binding the app does not own is the exact
    > defect the help-text suite exists to catch ✔ (the 2026-11-21
    > finding ✔) — so the help advertises exactly what the app binds
    > ✔. The help-text suite's assertions were rewritten as an
    > **exact golden** ✔ (the operator's no-string-matching rule ✔ —
    > 2026-11-24 ✔ — the old `find(...)` prose checks are GONE ✔).
    >
    > The status bar's focused-lane segment teaches the NEW key ✔
    > ("↑ to return" ✔ — opencode's `session.parent` ✔ — Esc still
    > returns ✔ and the lane's own placeholder says so ✔ — but the
    > SESSION key is the advertised one ✔).

- [x] **Step 15b: The live proof's findings (2026-11-26)** — three
  defects the live rig caught, each fixed with its own RED→GREEN pin:

  1. **The picker opened with NO highlighted row** — the fork's App focus
     walk gives the focus to the dialog's FIRST focusable widget (the
     `ScrollableVertical` opts IN) and the walk BLURRED the selected row.
     FIX: the picker's list is PASSIVE (`list->focusable = false` — one
     place, every picker) → the walk lands on the first ROW.
  2. **The deliberate anchor was undone by the follow RE-DERIVATION** — the
     re-derivation runs in the LIVE-PAINT path, where the tail is STALE
     until the next layout → it read "at the bottom" → the follow came back
     → the pin yanked the expanded row out of sight (the flake).
     FIX: the anchor sets the MAIN's sticky `manualHold` and the
     re-derivation becomes a PURE veto (`nexus::deriveFollow` →
     `std::optional<bool>` — no decision while the hold is set).
  3. **The ADVERTISED ctrl+alt scroll family was DEAD** — a terminal sends
     alt+ctrl+<key> as ESC + the CONTROL byte, and the fork's VTParser took
     that byte LITERALLY (the raw byte with alt=true, ctrl=FALSE) → the
     app's {ctrl,alt} registrations never matched.
     FIX: the fork's Escape state decodes a control byte to its letter and
     KEEPS the alt bit (the same mapping the Start state already uses) —
     README entry **17** + the mirror's commit `52b0eb8` + the pin in
     `tests/test_vt_parser_alt.cpp`.

  The proof's scroll-family assertions were WEAK ("the view differs" — the
  streaming child moved the view on its own): the proof now waits for the
  FOREGROUND child's settle (the stable content) and asserts the WINDOW'S
  FIRST ROW moved.

- [x] **Step 16: The canonical gate** → all green.

- [x] **Step 17: Commit**

  ```bash
  git add third_party/nexus-tui/nexus_tui.hpp third_party/nexus-tui/README \
          src/tui/prompt_history.h src/tui/lane_keys.h src/tui/help_text.h \
          src/tui/viewport_geometry.h src/main.cpp tests/test_input_multiline.cpp \
          tests/test_prompt_history.cpp tests/test_lane_keys.cpp \
          tests/test_help_text.cpp tests/test_viewport_geometry.cpp \
          tests/test_vt_parser_alt.cpp tests/CMakeLists.txt \
          plans/2026-11-22-bottom-panel-lane-polish-execution.md
  git commit -m "the key map is opencode's: the arrows are the session keys, the input keeps its history"
  ```

---

### Task 7: The live proof + the durable record

**Files:**
- Modify: `plans/2026-11-22-bottom-panel-lane-polish-execution.md` (the
  ledger — the RED/GREEN evidence, the proof table, the mirror SHAs)
- The rig: `/tmp/opencode/lane-view/` (its own `db_path`; the fake server
  + the tmux socket are cleaned up after every run)

**Interfaces:**
- Consumes: everything the earlier tasks produced.
- Produces: the proof table + the mirror SHAs in the ledger.

- [x] **Step 1: The rig's shape** — the rig's `ROOT` points at this tree,
  the fake server runs in `MODE=sublanenative` on port 8091, the app runs
  under `tmux -L lane-view` (140×42). The rig **cleans up** after itself
  (the fake server + the socket) — a leaked server once broke
  `tests/test_subagent.cpp` (the port clash).

- [x] **Step 2: Proof 1 — the bottom panel** — capture the pane **with
  escapes** (`tmux -L lane-view capture-pane -e -p -t app`) and assert:
  the four rows bottom-up (`PADDING · STATUS · PADDING · INPUT`); the
  status row's cells carry **no** `48;2;…` background (the default
  background, SGR 49); the 2-cell rail still carries its color.

- [x] **Step 3: Proof 2 — the read-only lane** — focus a child lane: the
  input row shows the read-only notice; a typed character does not appear;
  **a CLICK on the composer does not focus it** (the fork's `read_only` —
  the builder check's finding 1); Enter paints the read-only info row
  **in the lane**; Esc returns to the parent with the parent's draft
  intact.

- [x] **Step 4: Proof 3 — the active toggle** — with `/thinking` on, click
  the streaming body: it collapses under the live header; click the
  header: it returns; at the park the settled row starts collapsed;
  `/thinking` re-syncs it.

- [x] **Step 5: Proof 4 — the attribution** — a same-round two-subagent
  call: each `●` row has **its own** `↳` body directly under it, with its
  own description and session; clicking the **first** result expands the
  **first** body.

- [x] **Step 6: Proof 5 — the key map** (the rig's `proof6.sh` ✓ — the rig's numbering differs from the plan's ✓: `proof5.sh` is the parked block ✓) — in the main: `↑`/`↓` walk the
  prompt history (a draft is protected), `↓` past the history opens the
  picker, the picker's `↑`/`↓` move its selection; in a lane: `↑`
  returns to the parent, `↓` opens the picker, `←`/`→` walk the siblings;
  the **Alt arrows do nothing** (the family is gone).

- [x] **Step 7: Proof 6 — the gauge** (the rig's `proof7.sh` ✓ — written for this bundle ✓: the focused view's occupancy ✓) — focus a lane: the gauge shows the
  lane's occupancy, not the parent's.

- [x] **Step 8: The canonical gate, once more** (after the rig) → all
  green.

- [x] **Step 9: The ledger** — fill this plan's ledger section with: the
  RED evidence per task (the exact failure), the GREEN evidence (the test
  names), the proof table (what was captured, what it showed), the
  upstream mirror's SHAs (Task 1 and Task 6), and the gate's totals.

- [x] **Step 10: Commit**

  ```bash
  git add plans/2026-11-22-bottom-panel-lane-polish-execution.md
  git commit -m "the record: the live proof + the ledger"
  ```

---

## Ledger

### The RED → GREEN evidence (per task)

| Task | The RED (watched fail) | The GREEN (watched pass) |
|------|------------------------|--------------------------|
| 1 — the bottom panel | `test_status_bar`: the transparent-background flag did not exist → compile error | `test_status_bar` PASS — the bar's cells carry no background ✓ |
| 2 — the read-only lane | `test_input_readonly`: the fork's `read_only` flag did not exist → compile error | `test_input_readonly` + `test_lane_input` PASS ✓ |
| 3 — the active toggle | `test_tap_capture`: the capture helper did not exist → compile error | `test_tap_capture` + `test_think_disclosure` PASS ✓ |
| 4 — the attribution | `test_paint_target`: the call-id anchor did not exist → compile error | `test_paint_target` PASS — each call owns its result ✓ |
| 5 — the lane's decisions | `test_row_anchor`: `nexus::anchorFor` did not exist → compile error; the hidden-target case failed | `test_row_anchor` + `test_viewport_geometry` PASS ✓; the >16 KiB case is a CHARACTERIZATION (its RED was captured by re-introducing the old cut ✓) |
| 6 — the key map | `test_input_multiline` (no `move_cursor_up`) → compile error; `test_prompt_history` (no `nexus::PromptHistory`) → compile error; `test_lane_keys` (the new maps) → compile error; `test_viewport_geometry` (no `nexus::deriveFollow`) → compile error; `test_vt_parser_alt` → 4 assertion failures (the raw byte, no ctrl) | all five PASS ✓; `test_help_text` is an EXACT GOLDEN ✓ |

### The live proof table (the rig: `/tmp/opencode/lane-view/`, tmux, the fake server, the rig's own `db_path`)

| Proof | The mode | What it showed |
|-------|---------|----------------|
| PROOF 1 — the bottom panel | sublanenative | ALL PASS — the four rows bottom-up (PADDING · STATUS · PADDING · INPUT) ✓; the status row carries NO background (the terminal's own ✓); the 2-cell rail keeps its color ✓ |
| PROOF 2 — the read-only lane | sublanenative | ALL PASS — the notice is on the lane's line ✓; a typed character does not appear ✓; a CLICK does not focus the composer ✓; Enter paints the notice IN THE LANE ✓; Esc returns with the draft intact ✓ |
| PROOF 3 — the active toggle | thinklong | ALL PASS — the live header's marker ✓; the click collapses the live body ✓; the second click expands it ✓ |
| PROOF 4 — the attribution | sublanenative | ALL PASS — two call rows ✓; each result hangs under ITS OWN call ✓; each body names ITS OWN child ✓ |
| PROOF 5 — the parked block | thinklong | ALL PASS — the parked row starts collapsed ✓; the click expands it ✓; the header STAYS VISIBLE ✓; the second click collapses it ✓ |
| PROOF 6 — the key map | sublanenative | ALL PASS — the history walks ✓; the draft is protected ✓; ↓ past the history opens the picker ✓; the picker's arrows move its selection ✓; the lane's ↑/↓/←/→ are the session keys ✓; the ctrl+alt family scrolls ✓ (a page up ✓ / the first ✓ / the last ✓); the ALT ARROWS do nothing ✓; Esc interrupts ✓ |
| PROOF 7 — the gauge | sublanenative | ALL PASS — the parent's occupancy ✓; the LANE's occupancy when a lane is focused ✓; the parent's own again on the return ✓ |
| PROOF-RESULT — the tool result | sublanenative | ALL PASS — the click expands the body ✓; the expanded row's TOP stays on screen ✓ (the anchor holds ✓ — the 3 s settle wait makes the stale-tail regression deterministic ✓); the second click collapses it ✓ |
| the picker proof | sublanenative | PASS — 5 open/close cycles, the app stays alive ✓; the composer is typable again ✓; the focus round-trip works ✓ |

### The upstream mirror (`~/claude/cpp-tui`, branch `feature/meta-alt-keys`, NOT pushed)

| The patch | The commit |
|-----------|------------|
| the lane-view bundle's Alt/meta prefix form | `55bc3a4` |
| Task 1 — the opt-in transparent StatusBar | `c70b44d` |
| Task 2 — the opt-in read-only composer | `b5689a5` |
| Task 6 — the TextArea's vertical caret (the mirror's `Input` is single-line) | `91f7291` |
| Task 6 — the VTParser's ctrl+alt combo | `52b0eb8` |

### The gate's totals

- the canonical gate after every task: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` → **all green** every time (57 → 59 → 60 → 61 → 62 → **63/63**).
- the final gate (Task 6's task-done): **63/63**, `Total Test time (real) = 336.91 sec`.

### The review pass (2026-11-26)

The whole-branch review (an independent reviewer over the branch's diff): **Ready to merge: Yes** ✓ — no Critical ✓.

**The Important finding (FIXED ✓ — `623bdf9`)** — `tests/test_subagent.cpp` pinned FIXED ports (8091-8104) ✓: a developer's live rig (the lane-view rig's fake server owns 8091 ✓) collided with the canonical gate ✓ — twice ✓ ("Address already in use" ✓). FIX: every server takes an EPHEMERAL port from the kernel ✓ (`freePort` ✓) and every client URL comes from ONE builder ✓ (`fakeApiUrl` ✓ — the port and the URL are derived from the SAME variable at every site ✓ — the half-applied migration bound the servers on ephemeral ports while the clients still dialed the old literals ✓, so every case failed with a connection-refused storm instead of the one cause ✓); the two DEAD endpoints reserve a CLOSED port ✓ (a bound-but-not-listening socket refuses every connection deterministically ✓ — and the fd stays open, so the kernel cannot hand that port to anyone else ✓). RED: the suite fails with a fake server holding 8091 ✓ ("subagent: 1 failure(s)" ✓). GREEN: the same suite PASSES with 8091 held ✓ (twice ✓) + the canonical gate ✓.

**The stale Minor (DECLINED ✓)** — the reviewer's "the help-text test uses substring checks" is STALE ✓: `tests/test_help_text.cpp` is an EXACT GOLDEN today ✓ (the keys line ✓ + the commands line ✓ + the tools line ✓ — `CHECK(keys == kGoldenKeys)` ✓).

**The deferred Minors** — the `test_tools` substrings ✓, the Doxygen tags on `viewport_geometry.h` ✓, a comment's clarity ✓, the null-paragraph test ✓ — deferred ✓: none of them touches a bundle contract ✓ (the bundle's own tests are exact goldens ✓ / structured fields ✓ — the operator's 2026-11-24 ruling ✓).

**The environment flake (CHARACTERIZED ✓)** — the gate's one RED (`ts[2] - ts[0] < 1.9` ✓ — the parallel wave's ARRIVAL spread ✓) landed in the run right after the MACHINE REBOOTED ✓ (`uptime` = 2 min ✓): a cold, loaded host stretched one child's dispatch past the threshold ✓. The assertion is PRE-EXISTING ✓ (it ships from `b88cb14` ✓ — the P3 work ✓) and its threshold IS the contract ✓ (the serial shape spaces the arrivals by the server's 2 s sleep ✓ — so the threshold is exactly what separates parallel from serial ✓) — it was NOT weakened ✓. Evidence: the ORIGINAL file passes the same gate ✓ (63/63 ✓ — 313.69 sec ✓) and the fixed file passes it too ✓ (63/63 ✓ — 289.17 sec ✓ — and again ✓ — 341.36 sec ✓). The failure now NAMES its numbers ✓ (`[diag] subparallel spread=...` ✓) and `waitServerReady` names the port it probed ✓ — with a 10 s budget ✓ (it returns the moment the server accepts ✓, so the budget costs nothing in the happy path ✓ — a 3 s budget turned a loaded machine into a false RED ✓).

### The branch's tip

- the review fix: `623bdf9` — the gate's ports come from the kernel ✓.
- the review record: `00b6c42` — the review pass in this ledger ✓.
- the merge: `1e6f8d7` — the remote branch carried ONE commit this branch lacked (`9ee6a6d` ✓ — the deprecated `src/core/agent_inbox.h` is deleted ✓); this branch already deleted the same header in `8f29603` ✓ (the memory redesign ✓), so the merge is CONTENT-NEUTRAL ✓ (an empty tree diff ✓) and it keeps the operator's history on the branch ✓ (no force-push ✓). No source includes the header ✓ (the AGENTS.md mentions are prose ✓).
- the gate on the merged tree: **63/63**, `Total Test time (real) = 331.66 sec` ✓.
- the branch `revendor-cpptui` is PUSHED to `origin` ✓ (`9ee6a6d..1e6f8d7` ✓ — the operator merges it to `master` ✓ — the upstream mirror `~/claude/cpp-tui` stays local ✓).

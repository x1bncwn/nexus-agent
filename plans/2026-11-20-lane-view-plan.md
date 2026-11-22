# The lane view — implementation plan (2026-11-20)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make each subagent child lane a first-class view — Alt+arrows own the
lanes (the plain arrows go to the input line), the status bar shows the
**focused lane's own** context gauge over a structured usage channel, the
lane's scroll/pin geometry is exact (the wheel moves the lane), and a parked
thought row opens and closes **its own** body.

**Architecture:** Four new pure headers carry every decision that can be
decided without a terminal (the key map, the viewport arithmetic, the gauge's
text, the thought block's text); `src/main.cpp` wires them into the existing
one-renderer/many-targets architecture (the lane's `PaintTarget` already owns
its parts, rows, live state, recorder and viewport stores). The child's usage
reaches the UI over a push channel (`LlamaClient`'s usage sink → `ChildEvent::
Usage` → `AgentEvent::ChildUsage` → the lane's snapshot). The Alt/meta key
decoding is a **library** change in the vendored TUI (never app-side), pinned
by a unit test against the vendored header.

**Tech Stack:** C++17, CMake ≥ 3.16 + Ninja, jsoncpp, SQLite3, the vendored
`third_party/nexus-tui/` (single-header TUI), plain-`main()` unit tests.

**Spec:** `plans/2026-11-20-lane-view-design.md` (approved 2026-11-20, commit
`36d6174`). The plan argues from the spec; read both. The durable reference
note for the upstream library: `plans/reference-notes/cpp-tui.md`.

## Global Constraints

- **The canonical gate before EVERY commit** (the app must be closed — no
  live process may map `build/`'s binary or plugin `.so` files):
  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  → **all tests green** (the tree is at 49/49 before this bundle).
- **Iterate in `build-fix/`** (a separate Ninja tree, gitignored): the RED
  steps run `cmake --build build-fix --target <test-name>` and
  `ctest --test-dir build-fix -R <test-name>`. `build/` is only rebuilt by
  the canonical gate.
- **Library behavior lives in the library.** No app-side workaround for
  anything the TUI can do: the Alt/meta decoding is a patch in
  `third_party/nexus-tui/nexus_tui.hpp` with an entry in
  `third_party/nexus-tui/README` (the delta contract) that records the
  upstream intent. The app only reads `event.alt`.
- **No push to `jonoton/cpp-tui`** (verified: SSH = `x1bncwn`, push denied; no
  fork; no HTTPS credentials). The upstream-ready commit is **staged, not
  pushed**.
- **Structured data only.** The child's usage crosses the boundary as typed
  fields — never parsed out of prose.
- **No callback under `LlamaClient::mutex_`** — the usage sink fires after
  the lock is released.
- **House style:** 2-space indent, Doxygen `///` comments on new public
  members, no `//` for interface documentation, the existing naming
  (`camelCase` methods, `trailing_` members).
- **Never touch the production DB.** The live rig uses its own `db_path`.
- **Scope guard:** this bundle does NOT include the re-vendor (upstream
  HEAD's 5 commits + re-landing our 11 fork patches — the operator ruled:
  after this bundle **and** after the operator's live test) and does NOT
  include the `Input`'s prompt history (the operator ruled: the next
  bundle).

## Review Focus

The six failure modes a person using this would hit first — each gets a
test in the task that owns the code (or, where the seam is not unit-testable,
an explicit live check in Task 6):

1. **A lane focused while the parent keeps streaming** — the parent's paint
   must not move the lane's viewport, and the lane's pin must use the
   lane's own geometry. (Task 4: the viewport arithmetic; Task 6: the live
   check.)
2. **The wheel over the transcript while a lane is focused** — the lane
   scrolls and the main's hidden offset stays put (today: the base class
   writes its own `scroll_offset`, so the lane does not move at all).
   (Task 4: `wheelOffset` pins the arithmetic; Task 6: the live check.)
3. **A child whose usage arrives before any activity** — no phantom lane in
   the picker, and the gauge fills in when the lane appears. (Task 3: the
   buffered-usage contract; Task 6: the live check.)
4. **A terminal that sends the meta-prefix Alt form** (`ESC ESC [ A`) —
   exactly one `Alt+Up`, and **no** stray Escape (an Escape would cancel the
   running turn or leave the lane before the Alt+Up lands). (Task 1: the
   parser unit test.)
5. **A thought row clicked in a lane long after that lane's event** — the
   toggle must resolve the **owning** target (the parent's rows must not
   move, and the lane's block must not toggle the parent's). (Task 5: the
   owner-resolution contract; Task 6: the live check.)
6. **A usage event arriving on the worker thread** — the child's snapshot
   and the lane map are **UI-thread state**. The sink's event switch runs
   **inside the sink's own `app.post`** (`src/main.cpp` ~3136), so the
   `ChildUsage` case is already on the UI thread — the gauge is never read
   while the UI thread mutates the lane. **CORRECTION (verified during
   Task 3, 2026-11-20): this plan originally claimed a pre-existing
   off-thread defect in `ChildActivity` / `ToolCallStart` / `ToolCallEnd` /
   `JobSettled` / `AskQuestion` — that reading was WRONG: those cases sit
   in the same posted switch and are on the UI thread too.** There is no
   defect to report. (Task 3: the marshal verification; Task 6: the
   ledger correction.)

---

## File structure

**New (pure, header-only — each one decision, unit-testable, no terminal):**

| File | Responsibility |
|---|---|
| `src/tui/lane_keys.h` | The key map: `(key, ctrl, alt, laneFocused)` → a `ViewAction`. |
| `src/tui/viewport_geometry.h` | The viewport arithmetic: the pin target, the clamp, the wheel step. |
| `src/tui/context_gauge.h` | The context gauge's text + percentage (the formatting the status bar paints). |
| `src/tui/think_block.h` | The reasoning title/body split + the parked block's styled text. |

**New (tests):** `tests/test_lane_keys.cpp`, `tests/test_viewport_geometry.cpp`,
`tests/test_child_usage.cpp`, `tests/test_think_disclosure.cpp`,
`tests/test_vt_parser_alt.cpp`.

**Modified:**

| File | Change | Task |
|---|---|---|
| `third_party/nexus-tui/nexus_tui.hpp` | `VTParser`: the meta-prefixed sequence + the held Escape. | 1 |
| `third_party/nexus-tui/README` | The fork entry for the parser patch. | 1 |
| `src/main.cpp` | The key bindings, the picker's arrow ownership, the gauge, the wheel, the thought blocks. | 2–5 |
| `src/core/llama_client.{h,cpp}` | `UsageTotals::maxContextTokens`, `setUsageSink`, the two sink fire sites. | 3 |
| `src/tools/subagent.{h,cpp}` | `ChildEvent::Kind::Usage` + the child's sink wiring. | 3 |
| `src/agent.{h,cpp}` | `AgentEvent::ChildUsage` + the forward. | 3 |
| `src/tui/paint_target.h` | `ThinkBlock`: `title`, `dur`, `expanded`. | 5 |
| `tests/CMakeLists.txt` | The five new test targets. | 1–5 |
| `plans/2026-11-20-lane-view-execution.md` | The durable ledger (decisions, evidence, the gate + commit hashes). | 6 |

**One deviation from the spec, on purpose:** the spec's §2(a) introduces a
`UsageSnapshot` struct that duplicates `LlamaClient::UsageTotals` field for
field (it only adds the window). This plan **adds `maxContextTokens` to
`UsageTotals`** and uses `UsageTotals` as the snapshot everywhere (one
struct, not two). The spec's shape and every field are preserved.

---

### Task 1: The library — Alt/meta decoding in the vendored TUI

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` (the `VTParser` class:
  `process()`, `flushEscape()`)
- Modify: `third_party/nexus-tui/README` (the fork entry)
- Create: `tests/test_vt_parser_alt.cpp`
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `nexustui::VTParser::process(char) -> Event` and
  `nexustui::VTParser::flushEscape(Event&) -> bool` (both public today).
- Produces: the parser contract below — `ESC ESC [ A` yields **exactly one**
  `Event{type = Key, key = 1065, alt = true}` and **no** Escape event;
  `ESC` alone still flushes as key 27; `ESC ESC` still yields two Escape
  events (one per flush); `ESC x` still yields `key = 'x', alt = true`.
  `Event`'s fields are public (`key`, `ctrl`, `alt`, `shift`, `type`).

- [ ] **Step 1: Write the failing test** — `tests/test_vt_parser_alt.cpp`

  The file's helpers: a `feed(VTParser&, const std::string&)` that pushes
  every byte through `process()` and collects the events whose
  `type != EventType::None`; the house `CHECK(cond)` macro (copy the shape
  from `tests/test_mini_highlight.cpp`: print `FAIL <file>:<line>: <cond>`
  and count the failures, `return failures ? 1 : 0` at the end).

  The cases, with their exact assertions:

  ```cpp
  // 1. The meta form: EXACTLY ONE Alt+Up, and no standalone Escape.
  { VTParser p; auto e = feed(p, "\x1b\x1b[A");
    CHECK(e.size() == 1);
    CHECK(e[0].type == EventType::Key);
    CHECK(e[0].key == 1065);
    CHECK(e[0].alt);
    CHECK(!e[0].ctrl); }
  // 2. The other meta arrows: B/C/D -> 1066/1067/1068, alt set.
  // 3. The CSI form (unchanged): "\x1b[1;3A" -> one event, key 1065, alt.
  // 4. A lone ESC: feed("\x1b") -> no events; flushEscape(e) -> true,
  //    e.key == 27, !e.alt.
  // 5. ESC ESC (no sequence): feed -> no events; flushEscape -> key 27;
  //    flushEscape again -> key 27 (the double-Esc interrupt survives:
  //    Esc, Esc kills a running turn).
  // 6. ESC x (the classic form, unchanged): one event, key 'x', alt.
  // 7. A meta-prefixed MOUSE report keeps the user's Escape: feed
  //    "\x1b\x1b[<0;1;1M" -> exactly one event, type == EventType::Mouse;
  //    then flushEscape(e) -> true, e.key == 27, !e.alt (upstream #8's
  //    scenario: the Escape must not be swallowed by the mouse report).
  // 8. The PARAMETERIZED meta form (the buffer trap): "\x1b\x1b[1;3A" ->
  //    one event, key 1065, alt set (the parameters must survive the
  //    extra ESC: parseCSI strips exactly two bytes, so the buffer must
  //    be normalized to "\x1b[1;3A" before the parse).
  // 9. The meta form does NOT leak into the NEXT sequence: feed
  //    "\x1b\x1b[A" then "\x1b[B" -> the second event is a PLAIN Down
  //    (key 1066, !e[1].alt) — a leaked meta flag would alt-ify it.
  ```

- [ ] **Step 2: Run the test to verify it fails**

  Register the test in `tests/CMakeLists.txt` (the house shape — copy the
  `test_clickable_paragraph` block):

  ```cmake
  # The vendored TUI's Alt/meta decoding: ESC ESC [ A is exactly one
  # Alt+Up (no stray Escape), the lone Escape still flushes, and the
  # double-Esc interrupt survives. Synthetic bytes only — no terminal.
  add_executable(test_vt_parser_alt EXCLUDE_FROM_ALL test_vt_parser_alt.cpp)
  target_include_directories(test_vt_parser_alt PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(test_vt_parser_alt PRIVATE nexustui::nexustui)
  add_test(NAME vt_parser_alt COMMAND test_vt_parser_alt)
  ```

  Run: `cmake --build build-fix --target test_vt_parser_alt && ./build-fix/tests/test_vt_parser_alt`
  Expected: **FAIL** — case 1 yields three events (`Alt+ESC`, `[`, `A`) or
  the arrow without `alt`; case 5 yields one Escape, not two.

- [ ] **Step 3: Implement the parser patch** — `third_party/nexus-tui/nexus_tui.hpp`

  Add two members to `VTParser` (private): `int pending_escapes_ = 0;` (the
  ESC bytes held back) and `bool meta_ = false;` (the current sequence is
  meta-prefixed). Then implement this contract:

  1. `Start` + `ESC` → `pending_escapes_ = 1`, state = `Escape`.
  2. `Escape` + `ESC` → `pending_escapes_ = min(2, pending_escapes_ + 1)`,
     state stays `Escape` (**nothing is emitted** — the Escape decision is
     deferred until we know what the sequence is).
  3. `Escape` + `[` or `O` → `meta_ = (pending_escapes_ >= 2)`, state =
     `CSI`/`SS3` (the Escs stay pending).
  4. `Escape` + any other byte `c` → the classic **Alt+c**: `event.key = c`,
     `event.alt = true`; `pending_escapes_ = 0`, `meta_ = false`, state =
     `Start`. (Both Escs were the prefix → no Escape event.)
     **CORRECTION (2026-11-21, the final review): this step contradicted
     the binding design §5** ("If the next byte is not a sequence start,
     the pending ESC is emitted as a standalone Escape ... so `ESC ESC x`
     is still Escape, then Alt+x"). The spec is the binding authority, so
     the implementation now delivers the standalone Escape FIRST and the
     Alt+c after it (the parser delivers one event per call, so the
     Alt+c is queued).
  5. The `CSI`/`SS3` final byte → the event, plus:
     - **NORMALIZE THE BUFFER FIRST (a trap):** `parseCSI(seq)` strips
       exactly the first **two** bytes (`seq.substr(2)` — the "ESC ["),
       but the meta form's buffer holds **two** ESC bytes (`"\x1b\x1b[A"`).
       Parsing that buffer as-is leaves a stray `"["` in the parameter
       field: the final byte and the key code still come out right, but
       the parameter parse is garbage (`std::stoi` throws and the values
       silently fall back to 1) — and `ESC ESC [ 1;3A` would lose its
       modifier. So when `meta_` is set, strip the **extra** ESC before
       calling `parseCSI` (the buffer must look exactly like the
       single-ESC form: `"\x1b[A"`).
     - if `meta_` **and** the parsed event is a **Key** event with a
       **known** key code (`event.key != 0` — `parseCSI` maps `A/B/C/D` →
       1065–1068, `H` → 1003, `F` → 1004, `~` with p1 5/6 → 1001/1002,
       p1 3/2 → 1005/1006, and yields `key = 0` for anything unknown):
       `event.alt = true`; `pending_escapes_ = 0` (the Escs were the meta
       prefix); `meta_ = false`.
     - else if `meta_` (a mouse report or any other sequence): the event is
       delivered as-is; `pending_escapes_ = max(0, pending_escapes_ - 1)`
       (the **first** Escape was the user's keypress — upstream #8's rule;
       the rest belonged to the sequence); `meta_ = false`.
     - else: today's behavior, unchanged.
     - **EVERY return path out of the CSI/SS3 states must clear
       `meta_`** — including the focus-tracking early return (`ESC[I` /
       `ESC[O` → keys 1090/1091, ~1701) and the mouse branches. A leaked
       flag would silently alt-ify the **next** sequence the user sends.
  6. `flushEscape(Event&)` → if `pending_escapes_ > 0`: emit **one** Escape
     (`key = 27`, `alt = false`), decrement `pending_escapes_`; if any remain,
     stay in the `Escape` state (so the next flush emits the next one),
     otherwise state = `Start`; return true. With `pending_escapes_ == 0`,
     keep today's behavior exactly (flush a lone pending ESC as key 27).
     Note: the flush must fire on `pending_escapes_`, **not** only on
     `state_ == Escape` — after a mouse report the state is `Start` but the
     user's Escape is still pending.
     **CORRECTION (2026-11-21, the final review): this step is the defect
     the review found.** Counting the ESC bytes and flushing on the COUNT
     leaks a PHANTOM Escape after every COMPLETED sequence (the count is
     never cleared for an ordinary sequence) and resets the parser out of
     the bracketed-paste mode (the paste start produces no event, so the
     reader's grace flush lands right after it — the pasted bytes then
     arrive as key events instead of ONE Paste event). The flush now
     speaks for three DISTINCT things: a queued event, an Escape OWED by a
     meta-prefixed mouse report, and an Escape still WAITING for its
     sequence (`state_ == Escape`). A completed sequence owes NOTHING —
     upstream's own rule. The bracketed-paste mode survives the flush.
     The flush's public surface is unchanged (`flushEscape(Event&) -> bool`),
     plus a new `popPending(Event&)` for the queued events (the reader
     takes a queued event BEFORE it reads new input, so the order is
     right).

  Keep the parser's existing public surface unchanged (`process`, `flushEscape`,
  `in_sequence`).

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_vt_parser_alt && ./build-fix/tests/test_vt_parser_alt`
  Expected: **PASS** (all nine cases, 0 failures).

- [ ] **Step 5: Write the fork entry** — `third_party/nexus-tui/README`

  Append the next numbered entry (the list runs to 11) with: the date, the
  behavior, the **reason** (the Alt/meta form was unusable; upstream's #8
  emits the first Escape immediately, ours defers so the meta prefix can
  consume it — the deferred form is what makes `Alt+arrow` bindable), and
  the upstream intent (the same change as a PR to `jonoton/cpp-tui`; we
  cannot push — SSH authenticates as `x1bncwn` and the push is denied).

- [ ] **Step 6: Stage the upstream-ready commit (NOT pushed)**

  In `~/claude/cpp-tui` (the upstream clone), apply the same semantic change
  to `cpptui.hpp` (the upstream parser's shape differs: it already has the
  second-ESC branch from #8 and a `flush()`), commit it on a branch
  (e.g. `feature/meta-alt-keys`) with a message naming the behavior and the
  test expectations, and **do not push**. Record the commit hash in the
  ledger (Task 6).

- [ ] **Step 7: Run the canonical gate and commit**

  Run (the app must be closed):
  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  Expected: **all tests green** (49 + 1 = 50).

  ```bash
  git add third_party/nexus-tui/nexus_tui.hpp third_party/nexus-tui/README \
          tests/test_vt_parser_alt.cpp tests/CMakeLists.txt
  git commit -m "vendor: the Alt/meta decoding (ESC ESC [ A is one Alt+Up)"
  ```

---

### Task 2: The key map — the input owns the plain arrows, Alt owns the lanes

**Files:**
- Create: `src/tui/lane_keys.h`
- Create: `tests/test_lane_keys.cpp`
- Modify: `src/main.cpp` (the key registrations ~4205–4352, the `scrollBy`
  lambda ~4183, `focusParent` ~4218, `PickerDialog::on_event` ~123–133)
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Produces: `nexus::ViewAction` (the enum) and
  `nexus::mapViewKey(int key, bool ctrl, bool alt, bool laneFocused) ->
  ViewAction` — the enum's members: `None`, `ScrollUp`, `ScrollDown`,
  `PageUp`, `PageDown`, `JumpTop`, `JumpBottom`, `PrevLane`, `NextLane`,
  `OpenSubagentPicker`.
- Consumes: nexustui's key codes — 1065 up, 1066 down, 1067 right, 1068
  left, 1001 page-up, 1002 page-down, 1003 home, 1004 end.

- [ ] **Step 1: Write the failing test** — `tests/test_lane_keys.cpp`

  The house `CHECK` macro + `main()` returning the failure count. Assert the
  spec's table, row by row:

  ```cpp
  // The plain arrows: the Input owns them -> None.
  CHECK(mapViewKey(1065, false, false, false) == ViewAction::None);
  CHECK(mapViewKey(1066, false, false, false) == ViewAction::None);
  CHECK(mapViewKey(1067, false, false, true)  == ViewAction::None);
  CHECK(mapViewKey(1068, false, false, true)  == ViewAction::None);
  // Alt+Up/Down: scroll the focused view (main or lane).
  CHECK(mapViewKey(1065, false, true, false) == ViewAction::ScrollUp);
  CHECK(mapViewKey(1066, false, true, true)  == ViewAction::ScrollDown);
  // Alt+Left/Right: the sibling lanes; from the MAIN, Alt+Right opens the
  // subagent picker.
  CHECK(mapViewKey(1068, false, true, true)  == ViewAction::PrevLane);
  CHECK(mapViewKey(1068, false, true, false) == ViewAction::None);
  CHECK(mapViewKey(1067, false, true, true)  == ViewAction::NextLane);
  CHECK(mapViewKey(1067, false, true, false) == ViewAction::OpenSubagentPicker);
  // Alt+PgUp/PgDn/Home/End.
  CHECK(mapViewKey(1001, false, true, false) == ViewAction::PageUp);
  CHECK(mapViewKey(1002, false, true, true)  == ViewAction::PageDown);
  CHECK(mapViewKey(1003, false, true, false) == ViewAction::JumpTop);
  CHECK(mapViewKey(1004, false, true, true)  == ViewAction::JumpBottom);
  // The plain page/home/end keys still scroll the focused view.
  CHECK(mapViewKey(1001, false, false, false) == ViewAction::PageUp);
  CHECK(mapViewKey(1002, false, false, true)  == ViewAction::PageDown);
  CHECK(mapViewKey(1003, false, false, false) == ViewAction::JumpTop);
  CHECK(mapViewKey(1004, false, false, true)  == ViewAction::JumpBottom);
  // Ctrl never reaches the view map.
  CHECK(mapViewKey(1065, true, false, false) == ViewAction::None);
  CHECK(mapViewKey(1004, true, true, false)  == ViewAction::None);
  // An unknown key -> None.
  CHECK(mapViewKey('a', false, false, false) == ViewAction::None);
  ```

- [ ] **Step 2: Run the test to verify it fails**

  Register it in `tests/CMakeLists.txt` (the house shape; link
  `nexustui::nexustui` only if the header needs it — `lane_keys.h` is
  pure and needs nothing).

  Run: `cmake --build build-fix --target test_lane_keys`
  Expected: **FAIL to compile** — `tui/lane_keys.h` does not exist.

- [ ] **Step 3: Implement the map** — `src/tui/lane_keys.h`

  Header-only, `namespace nexus`, the `#ifndef NEXUS_TUI_LANE_KEYS_H` guard,
  Doxygen comments on the enum and the function. The body: `ctrl` → `None`;
  then the `alt` rows (1065 → `ScrollUp`, 1066 → `ScrollDown`, 1068 →
  `laneFocused ? PrevLane : None`, 1067 → `laneFocused ? NextLane :
  OpenSubagentPicker`, 1001 → `PageUp`, 1002 → `PageDown`, 1003 → `JumpTop`,
  1004 → `JumpBottom`); then the plain rows (1001 → `PageUp`, 1002 →
  `PageDown`, 1003 → `JumpTop`, 1004 → `JumpBottom`; the arrows → `None`);
  everything else → `None`.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_lane_keys && ./build-fix/tests/test_lane_keys`
  Expected: **PASS** (0 failures).

- [ ] **Step 5: Wire the bindings** — `src/main.cpp`

  - Add an `applyViewAction` lambda next to the existing `scrollBy` lambda:
    `ScrollUp/ScrollDown` → `scrollBy(∓3)`; `PageUp/PageDown` →
    `scrollBy(∓transcript->height)`; `JumpTop` → the focused view's offset
    0 + break its follow (the main: `followTail = false`; a lane: its
    `follow = false`); `JumpBottom` → re-arm the focused view's follow +
    `scrollTail()`; `PrevLane/NextLane` → the existing `cycleSibling(∓1)`;
    `OpenSubagentPicker` → the existing `openSubagentPicker()`.
  - Replace the four plain-arrow registrations (1065/1066/1067/1068) with
    **picker-only** routing: `if (g_activePicker && g_activePicker->is_open)
    g_activePicker->routeUp()/routeDown();` and nothing else — registered
    with `consume=false` so the event reaches the focused `Input`.
  - Register the **Alt** family (1065/1066/1067/1068/1001/1002/1003/1004)
    with `alt=true` and the default `consume=true` (the `Input` must not
    also move its caret on an Alt+Left), each calling
    `applyViewAction(mapViewKey(code, false, true, !focusedSession.empty()))`.
  - Re-point the existing plain PageUp/PageDown/Home/End registrations at
    `applyViewAction` (their behavior is unchanged).
  - Remove the plain-↑ binding of `focusParent()` — **Esc** already returns
    to the parent (`cancel`), and that path must stay.
  - **The picker's arrows have one owner:** delete the two arrow branches in
    `PickerDialog::on_event` (`if (e.is_nav_up()) { select(selected - 1);
    return true; }` and the `is_nav_down` twin). The app's registered keys
    own the picker's navigation; with the new `consume=false` registrations
    both would otherwise fire and the selection would move two rows per
    press.

- [ ] **Step 6: Build the app** — `cmake --build build-fix --target nexus-agent`
  Expected: compiles clean (no warnings about the unused `focusParent`
  binding — remove the lambda if it becomes unused).

- [ ] **Step 7: Run the canonical gate and commit**

  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  Expected: **all green** (50 + 1 = 51).

  ```bash
  git add src/tui/lane_keys.h tests/test_lane_keys.cpp tests/CMakeLists.txt src/main.cpp
  git commit -m "the lanes: the plain arrows go to the input, Alt owns the lanes"
  ```

---

### Task 3: The per-child usage channel + the focused lane's gauge

**Files:**
- Create: `src/tui/context_gauge.h`
- Create: `tests/test_child_usage.cpp`
- Modify: `src/core/llama_client.h` (the `UsageTotals` struct, a
  `UsageSink` alias, `setUsageSink`)
- Modify: `src/core/llama_client.cpp` (`noteUsage_` ~1833, the compaction's
  gauge block ~3150–3172, `setUsageSink` beside `setInfoSink` ~604)
- Modify: `src/tools/subagent.h` (`ChildEvent`), `src/tools/subagent.cpp`
  (`beginChild` ~458)
- Modify: `src/agent.h` (`AgentEvent`), `src/agent.cpp` (`forwardChildEvent`
  ~641)
- Modify: `src/main.cpp` (the event handler, the status gauge ~1620–1672)
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Produces:
  - `nexus::LlamaClient::UsageTotals` gains `long long maxContextTokens = 0;`
    (the resolved window; 0 = unresolved).
  - `nexus::LlamaClient::UsageSink = std::function<void(const UsageTotals&)>;`
    and `void setUsageSink(UsageSink sink);` — the sink fires on the worker
    thread, **outside** `mutex_`.
  - `nexus::SubagentRunner::ChildEvent::Kind::Usage` + the field
    `LlamaClient::UsageTotals usage;` (valid for `Kind::Usage` only).
  - `agent::AgentEvent::Type::ChildUsage` + the field
    `nexus::LlamaClient::UsageTotals childUsage;`.
  - `nexus::ContextGauge { std::string text; int percent; };` and
    `nexus::formatContextGauge(long long used, long long maxContextTokens)`.
- Consumes: `LlamaClient::getMaxContextTokens()` (the resolved window) and
  `usageTotals()` (the counters).

- [ ] **Step 1: Write the failing test** — `tests/test_child_usage.cpp`

  The house `CHECK` macro. The cases:

  ```cpp
  // The compact form: " 44.5K/1M 4% " (the percent is the integer
  // division; the text keeps the leading/trailing spaces the status bar
  // paints today).
  { auto g = formatContextGauge(44500, 1000000);
    CHECK(g.text == " 44.5K/1M 4% ");
    CHECK(g.percent == 4); }
  // 1.5M and the "no trailing .0" rule.
  { CHECK(formatContextGauge(1500000, 4000000).text == " 1.5M/4M 37% "); }
  { CHECK(formatContextGauge(1000, 2000).text == " 1K/2K 50% "); }
  // The unresolved window: " 44.5K/? " and percent 0.
  { auto g = formatContextGauge(44500, 0);
    CHECK(g.text == " 44.5K/? ");
    CHECK(g.percent == 0); }
  // The percent clamps at 99 (never 100).
  { auto g = formatContextGauge(1000000, 1000000);
    CHECK(g.percent == 99); }
  // Under 1000 tokens: the plain number.
  { CHECK(formatContextGauge(999, 1000000).text == " 999/1M 0% "); }
  ```

  (The exact strings must match the **current** status-bar formatting — the
  `pretty` lambda + the `snprintf` at `src/main.cpp` ~1628–1660 — which
  this task moves into the header unchanged.)

- [ ] **Step 2: Run the test to verify it fails**

  Register it in `tests/CMakeLists.txt`; run
  `cmake --build build-fix --target test_child_usage`
  Expected: **FAIL to compile** — `tui/context_gauge.h` does not exist.

- [ ] **Step 3: Implement the gauge's text** — `src/tui/context_gauge.h`

  Move the status bar's formatting here **unchanged**: the `pretty` lambda
  (the `K`/`M` compaction, one decimal, no trailing `.0`), the percent
  (`used * 100 / maxTok`, clamped to 99, 0 when the window is unresolved),
  and the two `snprintf` formats (`" %s/%s %d%% "` and `" %s/? "`). Return
  `{text, percent}` so the status bar keeps owning the color rule
  (`percent >= 80` → error, `>= 50` → warning, else success).

- [ ] **Step 4: Run the test to verify it passes**

  `cmake --build build-fix --target test_child_usage && ./build-fix/tests/test_child_usage`
  Expected: **PASS**.

- [ ] **Step 5: Add the usage sink to `LlamaClient`** — `src/core/llama_client.{h,cpp}`

  - `UsageTotals` gains `long long maxContextTokens = 0;`.
  - `using UsageSink = std::function<void(const UsageTotals&)>;` +
    `void setUsageSink(UsageSink sink);` (the setter takes `mutex_`, like
    `setInfoSink`).
  - A private member `UsageSink usageSink_;` + a private
    `publishUsage_()` that snapshots `usageTotals_` **under the lock**,
    releases it, and then calls the sink (**no callback under the lock**).
  - `noteUsage_()` ends by calling `publishUsage_()` after its lock scope.
    (Today `noteUsage_` takes the lock at the top and holds it through
    `persistUsageSnapshot`; restructure so the lock scope ends before the
    publish — the counters and the persisted snapshot are unchanged. The
    lock guard's scope must end before the publish, so the body goes into
    an explicit `{ ... }` block.)
  - The compaction's gauge block (~3160) calls `publishUsage_()` after its
    lock scope, so the lane's gauge **drops** with the compaction.
  - `publishUsage_()` fills `maxContextTokens` **inside its lock scope**:
    `snapshot.maxContextTokens = config_.maxContextTokens;` — the member
    read, **not** `getMaxContextTokens()`. The accessor takes `mutex_`
    itself (`llama_client.h` ~372) and `std::mutex` is **not** recursive:
    calling it from inside the lock scope **deadlocks**. (Verified
    2026-11-20: `getMaxContextTokens()` = `lock_guard(mutex_); return
    config_.maxContextTokens;`.)
  - The snapshot the sink receives is a **copy** (`UsageTotals` is a POD) —
    the sink must not see a later mutation of the client's counters, and
    the sink's own thread (the worker) may outlive the next request.

- [ ] **Step 6: Carry it through the child** — `src/tools/subagent.{h,cpp}`

  - `ChildEvent::Kind` gains `Usage`; `ChildEvent` gains
    `LlamaClient::UsageTotals usage;`.
  - In `beginChild()` (the child's construction path, ~458), after
    `client->init(cfg)`, wire:
    `client->setUsageSink([childSession, childSink](const LlamaClient::UsageTotals& u) { ChildEvent e; e.kind = ChildEvent::Kind::Usage; e.childSession = childSession; e.usage = u; if (childSink) childSink(e); });`
    — the same thread and the same path as the child's tool events.

- [ ] **Step 7: Cross the agent boundary** — `src/agent.{h,cpp}`

  - `AgentEvent::Type` gains `ChildUsage`; `AgentEvent` gains
    `nexus::LlamaClient::UsageTotals childUsage;`.
  - `Agent::forwardChildEvent()` maps `ChildEvent::Kind::Usage` → an
    `AgentEvent{type = ChildUsage, childSession = ce.childSession,
    childUsage = ce.usage}` (every other kind keeps today's mapping).

- [ ] **Step 8: The UI** — `src/main.cpp`

  - `ChildLane` gains `nexus::LlamaClient::UsageTotals usage;`.
  - The `ChildUsage` handler: if the lane exists → store the snapshot; else
    **buffer** it in a `std::map<std::string, UsageTotals> pendingUsage;`
    (keyed by the child's session) — `laneFor()` applies the buffered
    snapshot when it creates the lane (no phantom lane, no dropped usage).
  - The status bar's gauge section: when a lane is focused, read the
    **lane's** `usage.peakWindowTokens` and `usage.maxContextTokens`;
    otherwise the parent's (`agent.usageTotals().peakWindowTokens` +
    `agent.maxContextTokens()`). Paint it through
    `formatContextGauge(...)` (the text and the percent) and keep today's
    color rule.
  - **The handler must run on the UI thread — and it ALREADY does.** The
    `AgentEvent` sink fires on the **worker** thread (AGENTS.md: "the sink
    is invoked on the worker thread — recipients must marshal onto the UI
    thread (`cpptui::App::post`)"), and the sink's event switch lives
    **inside the sink's own `app.post`** (`src/main.cpp` ~3136): the outer
    sink lambda posts the whole switch, so every case — `ReplyChunk`,
    `ToolCallStart`/`ToolCallEnd`, `JobSettled`, `ChildActivity`,
    `AskQuestion`, `BusyChanged` — runs on the **UI thread**. The new
    `ChildUsage` case therefore touches the lane map **directly**, inside
    that switch: a SECOND `app.post` would be redundant (and would add a
    frame of lag). **CORRECTION (verified during Task 3, 2026-11-20):
    this step originally required a nested `app.post` and reported a
    pre-existing off-thread defect in the sibling cases — both readings
    were WRONG; there is no off-thread defect to report.**

- [ ] **Step 9: Build the app** — `cmake --build build-fix --target nexus-agent`
  Expected: compiles clean.

- [ ] **Step 10: Run the canonical gate and commit**

  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  Expected: **all green** (51 + 1 = 52).

  ```bash
  git add src/tui/context_gauge.h tests/test_child_usage.cpp tests/CMakeLists.txt \
          src/core/llama_client.h src/core/llama_client.cpp \
          src/tools/subagent.h src/tools/subagent.cpp \
          src/agent.h src/agent.cpp src/main.cpp
  git commit -m "the child's own gauge: the usage rides a structured channel"
  ```

---

### Task 4: The lane's viewport — the wheel moves the lane, the pin is exact

**Files:**
- Create: `src/tui/viewport_geometry.h`
- Create: `tests/test_viewport_geometry.cpp`
- Modify: `src/main.cpp` (`TailScroll::tailOffset` ~685, `TailScroll::on_event`
  ~563–678, `TailScroll::layout` ~722, the `scrollBy` lambda ~4183, the
  `/thinking` clamp ~3469–3477)
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Produces: `nexus::tailOffsetFor(int contentHeight, int viewportHeight)`,
  `nexus::clampOffset(int offset, int contentHeight, int viewportHeight)`,
  `nexus::wheelOffset(int offset, int wheelDelta, int contentHeight, int
  viewportHeight)` — all in `namespace nexus`.
- Consumes: nothing (pure arithmetic).

- [ ] **Step 1: Write the failing test** — `tests/test_viewport_geometry.cpp`

  ```cpp
  // The pin target: the content's last row sits ONE row above the input
  // line (the operator's 2026-10-18 ruling); 0 when everything fits.
  CHECK(tailOffsetFor(100, 20) == 81);   // 100 - 20 + 1
  CHECK(tailOffsetFor(21, 20) == 2);     // 21 - 20 + 1
  CHECK(tailOffsetFor(20, 20) == 0);     // the content fits exactly
  CHECK(tailOffsetFor(10, 20) == 0);     // the content fits
  CHECK(tailOffsetFor(0, 20) == 0);
  // The clamp: [0, tailOffset].
  CHECK(clampOffset(-5, 100, 20) == 0);
  CHECK(clampOffset(500, 100, 20) == 81);
  CHECK(clampOffset(40, 100, 20) == 40);
  // The wheel: up/down move three rows and clamp to the pin target.
  CHECK(wheelOffset(50, -1, 100, 20) == 47);
  CHECK(wheelOffset(50, 1, 100, 20) == 53);
  CHECK(wheelOffset(0, -1, 100, 20) == 0);
  CHECK(wheelOffset(81, 1, 100, 20) == 81);
  CHECK(wheelOffset(0, 1, 10, 20) == 0);  // the content fits -> no scroll
  ```

- [ ] **Step 2: Run the test to verify it fails**

  Register it; `cmake --build build-fix --target test_viewport_geometry`
  Expected: **FAIL to compile** — `tui/viewport_geometry.h` does not exist.

- [ ] **Step 3: Implement the arithmetic** — `src/tui/viewport_geometry.h`

  ```cpp
  int tailOffsetFor(int contentHeight, int viewportHeight) {
    if (viewportHeight <= 0 || contentHeight <= viewportHeight) return 0;
    return contentHeight - viewportHeight + 1;
  }
  int clampOffset(int offset, int contentHeight, int viewportHeight) {
    const int maxOffset = tailOffsetFor(contentHeight, viewportHeight);
    if (offset < 0) return 0;
    if (offset > maxOffset) return maxOffset;
    return offset;
  }
  int wheelOffset(int offset, int wheelDelta, int contentHeight, int viewportHeight) {
    const int step = wheelDelta < 0 ? -3 : 3;
    return clampOffset(offset + step, contentHeight, viewportHeight);
  }
  ```

  (Doxygen comments on each; the `+1` window's rationale in the header.)

- [ ] **Step 4: Run the test to verify it passes**

  `cmake --build build-fix --target test_viewport_geometry && ./build-fix/tests/test_viewport_geometry`
  Expected: **PASS**.

- [ ] **Step 5: Fix the wheel (the real bug)** — `src/main.cpp`

  In `TailScroll::on_event`, the wheel branch currently only calls
  `on_manual_scroll()` / `on_rearm()` and then **falls through to
  `ScrollableVertical::on_event`**, which adjusts the base class's own
  `scroll_offset` — so with a lane focused the wheel moved the **main's**
  hidden offset and the lane did not move at all.

  Replace that with: compute the new offset via
  `nexus::wheelOffset(activeOffset(), wheelDelta, content_height, height)`;
  if it changed → set `activeOffset()` to it, call `on_manual_scroll()` (the
  follow breaks) and **return true** (do **not** delegate the wheel to the
  base class). Keep today's wheel semantics: wheel-up breaks the follow; a
  wheel-down at the tail calls `on_rearm()`.

- [ ] **Step 6: Unify the clamps** — `src/main.cpp`

  - `TailScroll::tailOffset()` → `nexus::tailOffsetFor(content_height,
    height)`.
  - The `scrollBy` lambda → clamp with `nexus::clampOffset(...)` against
    the **pin target** (today it clamps with `content_height - height`,
    which disagrees with the pin by the `+1` window).
  - The `/thinking` collapse's stale-offset clamp (~3469): use the
    **active** target — `transcript->activeBuf().contentHeight()` for the
    height and `transcript->activeOffset()` for the offset (today it reads
    `curTarget->rows` + `transcript->scroll_offset`, which are the main's
    stores even when a lane is focused).

- [ ] **Step 7: Build the app** — `cmake --build build-fix --target nexus-agent`
  Expected: compiles clean.

- [ ] **Step 8: Run the canonical gate and commit**

  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  Expected: **all green** (52 + 1 = 53).

  ```bash
  git add src/tui/viewport_geometry.h tests/test_viewport_geometry.cpp tests/CMakeLists.txt src/main.cpp
  git commit -m "the lane's viewport: the wheel moves the lane, the pin is exact"
  ```

---

### Task 5: The thought blocks — each parked row opens its own body

**Files:**
- Create: `src/tui/think_block.h`
- Create: `tests/test_think_disclosure.cpp`
- Modify: `src/tui/paint_target.h` (the `ThinkBlock` struct)
- Modify: `src/main.cpp` (`reasoningSummary` ~1830, `collapseThinking` ~1899,
  the replay's parked-block rebuild ~2349, `appendPara` ~1231, the
  `/thinking` `flipParked` ~3422)
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Produces:
  - `nexus::splitThinkTitle(const std::string& text) ->
    std::pair<std::string, std::string>` — the reasoning title/body split
    (moved out of `main.cpp`'s `reasoningSummary` lambda, unchanged).
  - `nexus::buildThinkBlockText(const std::string& title, float sec, const
    std::string& body, bool expanded, const MiniTheme& mini, Color dim, const
    Color* background) -> StyledText` — the parked block's text: the settled
    header (the `+`/`-` marker follows `expanded`) plus the body when
    expanded.
  - `nexus::ThinkBlock` gains `std::string title; float dur = -1; bool
    expanded = false;` (the raw text stays in `full`; the summary string
    stays for the replay).
- Consumes: `nexus::buildThinkHeaderDone(title, sec, open)` (in
  `src/tui/transcript_layout.h`), `nexus::renderMarkdown` +
  `nexus::appendSpans` (in `src/tui/mini_highlight.h`).

- [ ] **Step 1: Write the failing test** — `tests/test_think_disclosure.cpp`

  The house `CHECK` macro + a `contains(const StyledText&, const
  std::string&)` helper that scans `st.spans()` for the substring (the
  shape `tests/test_mini_highlight.cpp` uses).

  ```cpp
  MiniTheme mini; Color dim{120, 120, 120}; Color bg{0, 0, 0};
  // Collapsed: the "+" marker and NO body.
  { auto st = buildThinkBlockText("the title", 4.0f, "the body text", false, mini, dim, &bg);
    CHECK(contains(st, "∴ + Thought"));
    CHECK(contains(st, "the title"));
    CHECK(!contains(st, "the body text")); }
  // Expanded: the "-" marker and the body.
  { auto st = buildThinkBlockText("the title", 4.0f, "the body text", true, mini, dim, &bg);
    CHECK(contains(st, "∴ - Thought"));
    CHECK(contains(st, "the body text")); }
  // The duration rides the header.
  { auto st = buildThinkBlockText("t", 61.0f, "", true, mini, dim, &bg);
    CHECK(contains(st, "1m 1s")); }
  // The title/body split: a leading "**Title**\n\n" is the title.
  { auto [title, body] = splitThinkTitle("**My title**\n\nthe body");
    CHECK(title == "My title");
    CHECK(body == "the body"); }
  // No title -> the whole text is the body.
  { auto [title, body] = splitThinkTitle("just text");
    CHECK(title.empty());
    CHECK(body == "just text"); }
  ```

- [ ] **Step 2: Run the test to verify it fails**

  Register it (link `nexustui::nexustui` — `StyledText` lives there);
  `cmake --build build-fix --target test_think_disclosure`
  Expected: **FAIL to compile** — `tui/think_block.h` does not exist.

- [ ] **Step 3: Implement the pure helpers** — `src/tui/think_block.h`

  - Move the `reasoningSummary` lambda's body here as
    `splitThinkTitle` (verbatim — the title is the leading `**bold**`
    block followed by a blank line; the body is the rest, trimmed).
  - `buildThinkBlockText`: build the header with
    `buildThinkHeaderDone(title, sec, expanded)`; color it with `dim`; when
    `expanded && !body.empty()`, append the body's markdown exactly as
    `collapseThinking` does today (`renderMarkdown(body, mini, dim,
    background, 0.6)` + `appendSpans`); the header and the body share ONE
    paragraph (the separator newline rides with the header span — the
    operator's "the header and the first body line merge" bug).

- [ ] **Step 4: Run the test to verify it passes**

  `cmake --build build-fix --target test_think_disclosure && ./build-fix/tests/test_think_disclosure`
  Expected: **PASS**.

- [ ] **Step 5: Give the blocks their own state** — `src/tui/paint_target.h`

  `ThinkBlock` gains `std::string title; float dur = -1; bool expanded =
  false;` (with Doxygen comments: the title/dur rebuild the header; the
  expanded flag is the block's own disclosure state).

- [ ] **Step 6: Make the parked row clickable** — `src/main.cpp`

  - `appendPara` gains a `bool clickable = false` parameter: when true it
    creates a `ClickableParagraph` (from `src/tui/clickable_paragraph.h`)
    instead of a `Paragraph` (the return type stays
    `std::shared_ptr<Paragraph>` — `ClickableParagraph` derives from it).
  - The live trio's **body** paragraph (`curTarget->live.thinkingPara`,
    created in `paintLiveBlocks`) is created with `clickable = true`.
  - `collapseThinking` (the park): store `title`, `dur` and
    `expanded = showThinking` in the block; build the paragraph's text with
    `buildThinkBlockText(...)`; and attach the click handler:
    `on_activate` → find the block in the **owning** target's
    `collapsedThink` by paragraph pointer → flip its `expanded` → rebuild
    with `buildThinkBlockText` → `set_styled` → `fitPara` → `markDirty`.
    The handler captures the owning `PaintTarget*` (the lane's target
    address is stable — the lane map is node-based) because a lane's row is
    clicked long after the lane's event, when `curTarget` is the main.
  - The replay path (~2349) rebuilds the parked block through the same
    helper, with `expanded = showThinking` (the per-block state is UI state;
    it is not persisted).

- [ ] **Step 7: `/thinking` stays the master** — `src/main.cpp`

  In `flipParked` (the `/thinking` handler): for each block, set
  `blk.expanded = showThinking`, rebuild the text with
  `buildThinkBlockText(blk.title, blk.dur, blk.full, blk.expanded, ...)`
  (the body is the title-stripped split of `blk.full` — use
  `splitThinkTitle`), `set_styled`, `fitPara`, `markDirty`. The byte-flip
  hack (the `hdr[4] = ...` line) goes away. The live block's body keeps
  following the global `showThinking` (unchanged).

- [ ] **Step 8: Build the app** — `cmake --build build-fix --target nexus-agent`
  Expected: compiles clean.

- [ ] **Step 9: Run the canonical gate and commit**

  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  Expected: **all green** (53 + 1 = 54).

  ```bash
  git add src/tui/think_block.h src/tui/paint_target.h tests/test_think_disclosure.cpp \
          tests/CMakeLists.txt src/main.cpp
  git commit -m "the thought blocks: each parked row opens its own body"
  ```

---

### Task 6: The live proof + the ledger

**Files:**
- Create: `plans/2026-11-20-lane-view-execution.md` (the durable ledger)
- Modify: `scripts/loadtest/` only if the rig needs a new mode (the
  `sublanenative` mode exists — use it)

**Interfaces:**
- Consumes: the fake server (`scripts/loadtest/fake_sse_server.py`,
  `MODE=sublanenative`), `tmux`, the app's own keys.
- Produces: the capture directory `/tmp/opencode/lane-view/` (the pane
  captures + a `PROOF.txt` transcript) and the ledger entry.

- [ ] **Step 1: Start the rig**

  Start a **fresh** fake server per run (`MODE=sublanenative`) on a free
  port; kill it by its exact PID afterwards (a stale server on the port
  silently breaks the rig). Use the rig's own config
  (`scripts/loadtest/config.loadtest.json` → `scripts/loadtest/loadtest.db`) —
  **never** the production DB.

- [ ] **Step 2: Drive the bundle under `tmux` and capture the panes**

  Drive, in order, capturing each pane:

  1. **Alt+Right** from the main → the subagent picker opens (the plain ↓
     no longer does).
  2. **Enter** → the lane is focused; the status gauge shows the **child's**
     numbers (not the parent's).
  3. **Alt+↑ / Alt+↓ / Alt+PgUp / Alt+PgDn** → the lane scrolls; **Alt+End**
     → the lane pins to its tail (the follow re-arms); **Alt+Home** → the
     lane's top.
  4. The **plain ↑/↓** → the input line keeps them (the transcript does not
     scroll); **←/→** → the caret moves in the input.
  5. The **wheel** over the lane → the lane scrolls (the main's hidden
     offset stays put); a **drag** over the lane → the lane scrolls and the
     follow breaks; a drag released at the bottom → the follow re-arms.
  6. A **click** on a parked thought row → that block opens; a second click
     → it closes; **Ctrl+T** → every block in the main and the lane flips.
  7. A **click** on a tool-result row → the lane's result expands (the
     existing parity, re-verified).
  8. **Esc** → back to the parent; the parent's gauge returns.

  Save the captures under `/tmp/opencode/lane-view/` and write
  `PROOF.txt` (the key sequence + what each capture shows).

- [ ] **Step 3: Eyeball the captures** (the house rule: a `src/main.cpp`
  change is not committed on a green build alone)

  Check: the gauge reads the child's numbers while a lane is focused; the
  lane's scroll and pin behave; the plain arrows reach the input; the
  thought block toggles in the lane; `/thinking` still flips everything; no
  blank rows, no double moves, no stray Escape (the turn must not be
  cancelled by an Alt+arrow).

- [ ] **Step 4: Write the ledger** — `plans/2026-11-20-lane-view-execution.md`

  The durable record (the shape of
  `plans/2026-11-19-single-child-path-execution.md`): the decisions (the key
  map, the usage channel, the wheel fix, the block disclosure, the parser
  patch), the **deviation** (one `UsageTotals` instead of two structs; no
  per-target content-height store — the viewport's `content_height` **is**
  the active target's measured height), the evidence (the test counts, the
  gate output, the live captures' paths, the upstream-staged commit hash),
  and the operator's two rulings (the re-vendor after the live test; the
  `Input`'s history next bundle).

  It also records the **CORRECTION** of this plan's planning-time finding:
  the plan claimed a pre-existing off-thread widget mutation (the
  `ChildActivity` → `childPaint`, `ToolCallStart`/`ToolCallEnd`,
  `JobSettled` and `AskQuestion` cases mutating widgets from the worker
  thread without `app.post`). **Verified during Task 3: that reading was
  WRONG** — the sink's event switch is posted as a whole
  (`src/main.cpp` ~3136), so every one of those cases runs on the **UI
  thread**. There is no defect to report and nothing to defer: the
  operator's "report, do not fix" ruling has no subject.

- [ ] **Step 5: Run the canonical gate and commit**

  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
  Expected: **all green** (54).

  ```bash
  git add plans/2026-11-20-lane-view-execution.md
  git commit -m "the lane view: the live proof + the ledger"
  ```

---

## Self-review

- **Spec coverage:** G1 (the input owns the arrows) → Task 2; G2 (Alt owns
  the lanes) → Task 2; G3 (the per-child gauge) → Task 3; G4 (the lane
  scroll is exact) → Task 4; G5 (the per-block disclosure) → Task 5; G6
  (`/thinking` stays universal) → Task 5; G7 (parity preserved) → every
  task (the same painters, the same targets) + Task 6's live proof. The
  spec's §5 (the library patch) → Task 1. The spec's non-goals and the
  operator's two rulings → the Global Constraints. ✅
- **Step scan:** every step names one action with a checkable result; the
  test steps carry the assertions; the code steps carry the signature, the
  file and the pinned values. ✅
- **Type consistency:** `ViewAction`/`mapViewKey` (Task 2) are consumed by
  Task 2's wiring only; `UsageTotals` + `UsageSink` + `ChildEvent::Kind::
  Usage` + `AgentEvent::ChildUsage` + `formatContextGauge` (Task 3) are
  consistent across Tasks 3 and 6; `tailOffsetFor`/`clampOffset`/
  `wheelOffset` (Task 4) are used by Task 4's wiring; `splitThinkTitle` +
  `buildThinkBlockText` + `ThinkBlock`'s new fields (Task 5) are used by
  Task 5's wiring and Task 6. ✅
- **Review Focus:** the six failure modes each have an owning task
  (1 → 4/6, 2 → 4/6, 3 → 3/6, 4 → 1, 5 → 5/6, 6 → 3/6). ✅
- **Proportion:** the plan states contracts and assertions, not bodies;
  the only code blocks are the test assertions, the pure helpers' semantics
  and the shell commands. ✅

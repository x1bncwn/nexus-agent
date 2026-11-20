# The lane view — design (2026-11-20)

Status: **approved** (operator, 2026-11-20). Direction ruled by the
operator: **plain arrows belong to the input line; Alt+arrows own the
lanes**. Approach **A** ("one lane view, one key map, one usage channel")
chosen by the operator; the picker opens with **Alt+Right** from the main
view. The builder check's ten questions are dispositioned in *The builder
check* below.

**The operator's two rulings (2026-11-20):**
- The **re-vendor** (upstream HEAD's 5 commits + re-landing our 11 fork
  patches) happens **after this bundle and after the operator's live test**
  of it.
- The `Input`'s **prompt history / vertical caret** is the **next bundle**,
  not this one.

Location note: this repo keeps its design documents under `plans/` (the
established convention — `plans/2026-11-19-single-child-path-design.md`,
`plans/2026-11-14-child-lane-rendering-spec.md`), so the doc lives there
instead of `docs/superpowers/specs/`.

## Intent

A subagent child lane must be a **first-class view**, not an after thought:
the operator can navigate to it, scroll it, pin it to its tail, read its
context gauge, and open/close its reasoning and tool blocks — with the same
chrome and the same affordances the parent transcript has. The lane already
IS a first-class paint target (one renderer, many targets); what is missing
is the operator-facing half: the keys are wrong, the gauge is the parent's,
the thought blocks are not clickable, and the viewport geometry is shared
between the main and the lanes.

Why now: the 2026-11-19 single-child-path bundle made every child drive the
same engine as the parent and made the lane's body the main's body (1:1
parity). The rendering half is done; the **viewing** half is not. The
operator's live runs now show a child that behaves like the parent but
cannot be *read* like the parent.

## Goals

- **G1 — The input owns the plain arrows.** ↑↓←→ in the transcript do
  nothing; the `Input` widget gets them (←/→/Home/End move the caret —
  the `Input` handles those today; ↑/↓ are inert there, so the transcript
  simply stops eating them).
- **G2 — Alt owns the lanes.** Alt+←/→ walk the sibling lanes; Alt+↑/↓,
  Alt+PgUp/PgDn, Alt+Home/End scroll/jump the **focused view** (the main
  transcript or the focused lane). Alt+Right from the main opens the
  subagent picker.
- **G3 — A per-child context gauge.** The status bar shows the **focused
  lane's** context occupancy (the parent's when the main is focused). The
  numbers come from the child's own provider-reported usage, over a
  **structured** channel — never scraped from text.
- **G4 — Lane scroll is exact.** The lane's pin-to-bottom, drag clamp and
  key scrolling use **the lane's own** content geometry (today one
  `content_height` is shared by every target).
- **G5 — Per-block thought disclosure.** A parked `∴ ± Thought` row is a
  click target that opens/closes **its own** body — in the main and in every
  lane.
- **G6 — `/thinking` stays universal.** It remains the master switch over
  every parked block in every target (it overrides the per-block clicks).
- **G7 — Parity is preserved.** One renderer, many targets: every lane
  affordance is the main's affordance, painted by the same painters.

## Non-goals

- A split-pane layout (the lane beside the main) — rejected (Approach C).
- Persisting the child's context window per session, or seeding a lane's
  gauge from the child's persisted `usage.*` KV at lane creation (the gauge
  fills in on the child's first request).
- Changing the parent's gauge semantics (the peak, the calibration, the
  compaction reset — all unchanged).
- Re-keying the tool-result rows, the picker, or the dialogs.
- Any change to the child's request path, compaction, or seed contract.

## Anti-goals

- A second renderer or a second widget tree for lanes.
- Structure inferred from prose (no parsing the child's text for tokens,
  titles, or block boundaries).
- A polling loop for the child's usage (the channel is push-based).
- Regressing the double-Esc interrupt path (Esc, Esc kills a running turn).
- **An app-side workaround for a capability the library should provide**
  (the operator's rule, 2026-11-20: if we re-vendor or upstream patches it
  later, the app code would become unnecessary). Library behavior lands in
  the vendored fork (`third_party/nexus-tui/`), staged for upstream with a
  `README` entry — never in `src/main.cpp`.

## Constraints

- C++17, the house style (2-space indent, Doxygen `///` comments, heavy
  header contracts).
- The UI thread owns every widget, target and viewport store; the worker
  thread owns the engines. The usage channel crosses the boundary as an
  event (the worker → `AgentEvent` → `App::post` → the UI).
- No callback may run while `LlamaClient::mutex_` is held.
- Tests are pure logic (`tests/test_*.cpp`, plain `main()` + asserts) and
  are registered in `tests/CMakeLists.txt`.
- The canonical gate before every commit:
  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`.
- A live test (fake server, `MODE=sublanenative`) is required for any
  change that touches `src/main.cpp` or the lane rendering.
- The production DB is read-only for this work; the rig uses its own
  `db_path`.
- **Library changes live in the library.** `third_party/nexus-tui/` is our
  fork of `jonoton/cpp-tui`; a behavior change is made **there** (never as
  an app-side workaround), and every fork entry lands in
  `third_party/nexus-tui/README` with its reason and its upstream intent.
  A re-vendor must be able to drop the entry (upstream landed it) or
  re-apply it (upstream did not) **without changing the app**.
- **The re-vendor is not in this bundle — the operator ruled: after this
  bundle, and after the operator's live test of it.** Upstream is 5 commits
  ahead of our base (`d7a4d0b`) — including a 549-line parser rewrite —
  and re-vendoring means re-landing our 11 fork patches on top. That is
  its own project; this bundle only makes the Alt patch upstreamable.

## Approaches

**A — One lane view, one key map, one usage channel. CHOSEN.**
Plain arrows → the input; Alt+arrows → the lanes; a push-based, structured
usage channel (`LlamaClient` → `ChildEvent` → `AgentEvent` → the UI) feeds a
per-lane gauge; each target carries its own viewport geometry; each parked
thought block toggles its own body. One renderer, many targets — the lane
gains the parent's affordances without a second paint path.

**B — Minimal remap + DB-backed child gauge. REJECTED.**
Only Alt+←/→ switch lanes; plain PgUp/PgDn/wheel/drag scroll; the child's
gauge is read from the child's persisted `usage.*` KV when a lane is
focused. Cheaper, but the gauge is stale between focus changes, the child's
window is not persisted at all, and the read happens on the UI thread. It
also leaves the thought blocks non-clickable.

**C — Split-pane lane view. REJECTED.**
The lane becomes a real pane with its own header, gauge and scrollbar next
to the main transcript. The highest chrome fidelity, but it introduces a
second widget tree and a second layout pass per frame, and it puts the
"one renderer, many targets" seam — the property the operator explicitly
asked to keep ("child render same as fucking parent") — at risk.

## The design

### 1. The key map

**The map is data.** A new pure header (`src/tui/lane_keys.h` — the builder
may name it differently) holds the whole mapping so it can be unit-pinned:

```cpp
namespace nexus {

/// What a key press means for the transcript view.
enum class ViewAction {
  None,
  ScrollUp,        ///< the focused view up N rows
  ScrollDown,
  PageUp,
  PageDown,
  JumpTop,
  JumpBottom,      ///< pin to the bottom (re-arms the follow)
  PrevLane,        ///< the previous sibling lane
  NextLane,        ///< the next sibling lane
  OpenSubagentPicker,
};

/// The key map: (key code, ctrl, alt, a lane is focused) -> the action.
/// `key` is nexustui's code (1065 up, 1066 down, 1067 right, 1068 left,
/// 1001 page-up, 1002 page-down, 1003 home, 1004 end).
ViewAction mapViewKey(int key, bool ctrl, bool alt, bool laneFocused);

}  // namespace nexus
```

The map:

| key | main focused | lane focused |
|-----|--------------|--------------|
| ↑ ↓ ← → (plain) | `None` (the Input owns them) | `None` |
| Alt+↑ | `ScrollUp` | `ScrollUp` (the lane) |
| Alt+↓ | `ScrollDown` | `ScrollDown` (the lane) |
| Alt+← | `None` | `PrevLane` |
| Alt+→ | `OpenSubagentPicker` | `NextLane` |
| Alt+PgUp | `PageUp` | `PageUp` (the lane) |
| Alt+PgDn | `PageDown` | `PageDown` (the lane) |
| Alt+Home | `JumpTop` | `JumpTop` (the lane) |
| Alt+End | `JumpBottom` | `JumpBottom` (the lane, re-arms its follow) |
| PgUp / PgDn (plain) | `PageUp` / `PageDown` | same, on the lane |
| Home / End (plain) | `JumpTop` / `JumpBottom` | same, on the lane |
| Esc | the existing behavior | **return to the parent** (already implemented) |
| Ctrl+T / `/thinking` | the universal thought toggle | the same (already universal) |
| wheel | scroll the main; wheel-**up** breaks the follow, a wheel-**down** at the tail re-arms it (today's semantics) | the same, on the **lane** (the lane's follow breaks; the lane's tail re-arms) |
| drag | scroll the main (the drag breaks the follow; a release at the bottom re-arms it) | the same, on the **lane** |

**Picker routing stays — and has exactly ONE owner.** The plain arrows are
also how an open picker moves its selection: the app's registered arrow
keys check `g_activePicker` first and route to it. That check stays **in
front of** the map — so the picker keeps working, and with no picker open
the plain arrows fall through to the `Input` (the registrations must use
`consume=false` so the event reaches the focused widget).

**The double-move trap (found by the builder check):** `PickerDialog::on_event`
also handles ↑/↓ itself (`is_nav_up()` / `is_nav_down()` → `select(±1)`).
Today the app's registrations use `consume=true`, so the event never
reaches the dialog and only ONE move happens. With `consume=false` (which
G1 needs, so the Input gets the arrows) **both** would fire → the selection
would jump two rows per press. **The app's registered keys own the picker's
arrows**: the two arrow branches in `PickerDialog::on_event` are **removed**
(one owner, one move). The dialog keeps its row-key handling.

**Plain ↑/↓ in the prompt — the library's business, not the app's.** The
app's job is to stop eating the arrows; what the `Input` then does with
them is the Input's contract. Today the vendored `Input` handles
←/→/Home/End (the caret) and **ignores** ↑/↓ — there is no prompt history
and no vertical caret movement. This bundle does **not** add either: the
operator ruled it the **next bundle**, and by the standing rule it would
land in the library (upstream first, mirrored into the fork), never as
app-side input handling.

**Registration sketch** (`src/main.cpp`):

```cpp
// The plain arrows: the PICKER's navigation only. The input line owns
// them (the operator's ruling) — so with no picker open they do nothing.
app.register_key(1065, [&] { if (pickerOpen()) g_activePicker->routeUp(); },
                 false, false, false, /*consume=*/false);
app.register_key(1066, [&] { if (pickerOpen()) g_activePicker->routeDown(); },
                 false, false, false, /*consume=*/false);
app.register_key(1068, [&] { if (pickerOpen()) g_activePicker->routeUp(); },
                 false, false, false, /*consume=*/false);
app.register_key(1067, [&] { if (pickerOpen()) g_activePicker->routeDown(); },
                 false, false, false, /*consume=*/false);
// The Alt family: the lanes + the focused view's scrolling.
app.register_key(1065, [&] { applyViewAction(ViewAction::ScrollUp); },
                 false, /*alt=*/true);
... etc
```

`applyViewAction` is the single place that maps an action onto the state:
`ScrollUp/ScrollDown` → `scrollBy(∓3)`; `PageUp/PageDown` →
`scrollBy(∓height)`; `JumpTop` → offset 0 + break the follow; `JumpBottom`
→ re-arm the follow + `scrollTail()`; `PrevLane/NextLane` → the sibling
walk; `OpenSubagentPicker` → the picker.

**The current behaviors that move:** `focusParent()` was bound to the plain
↑; it moves to **Esc** only (Esc already returns to the parent — that
stays). The plain ↓ opened the picker; it moves to **Alt+→**.

### 2. The per-child usage channel (structured)

A push-based channel, worker → UI, carrying the child's own numbers.

**(a) `LlamaClient` grows a usage sink** (`src/core/llama_client.h`):

```cpp
/// A snapshot of the session's usage counters + the resolved window.
struct UsageSnapshot {
  long long peakWindowTokens = 0;    ///< the monotonic occupancy (the gauge)
  long long lastInputTokens = 0;
  long long lastCacheReadTokens = 0;
  long long lastOutputTokens = 0;
  long long inputTokens = 0;         ///< cumulative
  long long outputTokens = 0;        ///< cumulative
  long long maxContextTokens = 0;    ///< the resolved window (0 = unresolved)
};
using UsageSink = std::function<void(const UsageSnapshot&)>;
void setUsageSink(UsageSink sink);
```

The sink fires from two places, **outside `mutex_`** (the house rule: no
callbacks under the lock — the snapshot is copied under the lock, the sink
is called after it is released):

1. `noteUsage_()` — after the counters are updated (the provider's report
   arrived).
2. the compaction's gauge reset — the peak drops on compaction; the lane's
   gauge must drop with it.

**(b) `SubagentRunner::ChildEvent` carries it** (`src/tools/subagent.h`):

```cpp
struct ChildEvent {
  enum class Kind { Reason, Text, ToolStart, ToolEnd, Settled, Usage };
  ...
  UsageSnapshot usage;   ///< Kind::Usage only
};
```

`beginChild()` wires the child's client sink to the child's event sink
(same thread, same path as the tool events):

```cpp
client->setUsageSink([childSession, childSink](const UsageSnapshot& u) {
  ChildEvent e;
  e.kind = ChildEvent::Kind::Usage;
  e.childSession = childSession;
  e.usage = u;
  if (childSink) childSink(e);
});
```

**(c) `AgentEvent` grows a `ChildUsage` type** (`src/agent.h`) — it
carries the **whole `UsageSnapshot`** (a small POD; one event per request,
so there is no reason to project four fields and lose the rest):
`Agent::forwardChildEvent` maps `ChildEvent::Kind::Usage` onto it. A
dedicated event type (not an overloaded `ChildActivity` kind) keeps the
contract explicit.

**(d) The UI keeps the per-lane usage** (`src/main.cpp`):

```cpp
struct ChildLane {
  ...
  nexus::LlamaClient::UsageSnapshot usage;  ///< the child's own counters
};
```

The `ChildUsage` handler stores the snapshot on the lane (by
`childSession`). **The usage may arrive before any activity** (a child that
speaks only through tool calls could report usage first): the handler
**buffers** the snapshot in a small `session → UsageSnapshot` map, and
`laneFor()` applies the buffered snapshot when the lane is created — so no
phantom lane appears in the picker and no usage is dropped.

The status bar's gauge section then reads:

```cpp
long long used = u.peakWindowTokens;      // the parent's (unchanged)
long long maxTok = agent.maxContextTokens();
if (!focusedSession.empty()) {             // the focused lane's own numbers
  auto it = childLanes.find(focusedSession);
  if (it != childLanes.end()) {
    used = it->second.usage.peakWindowTokens;
    maxTok = it->second.usage.maxContextTokens;
  }
}
```

The gauge's format, colors and pressure thresholds are unchanged — only the
numbers change. A lane with no usage yet shows the same `?` the parent
shows when the window is unresolved.

**(e) The subagent picker shows each child's gauge.** The picker rows carry
the lane's occupancy (`desc · 12.3K/1M 12%`), so the picker doubles as the
lane dashboard. (A convenience, not a goal — the builder may drop it if it
complicates the picker.)

### 3. Per-target viewport geometry

`TailScroll` keeps **one** `content_height` today, so the main's and the
lanes' geometry overwrite each other. The fix follows the existing
"the target owns its view stores" pattern (the lane already owns its
scroll offset and its follow flag):

- `PaintTarget` gains `int contentHeight = 0;` (its own measured height).
- `TailScroll::setActiveLane(parts, offset, heightStore)` takes the active
  target's height store alongside its offset store (the same pointer
  pattern).
- `TailScroll::layout()` writes the measured height into the active target's
  store (it already measures the active buffer) and reads the pin target
  from it.
- `scrollBy()` clamps against the **pin target** (`tailOffset()`), not
  `content_height - height` — the two formulas differ by the deliberate
  `+1` blank window, and the scroll clamp must not disagree with the pin
  (the drag clamp already uses `tailOffset()`; the key clamp did not).
- **The wheel must move the ACTIVE target (a real bug, found by the
  builder check).** `ScrollableVertical::on_event` adjusts **its own**
  `scroll_offset` member on a wheel event — but `TailScroll` routes the
  offset through `activeOffset()` (the lane's store). With a lane focused,
  the wheel today moves the **main's hidden offset** and the lane does not
  move at all (the drag path is correct — it uses `activeOffset()`). So
  `TailScroll::on_event` must handle the wheel itself: move
  `activeOffset()` by ±3, clamped to the active target's tail offset, and
  **not** delegate the wheel to the base class (the base would move its own
  member behind the lane's back).
- The `/thinking` collapse's stale-offset clamp (which reads
  `curTarget->rows` and `transcript->scroll_offset` — the MAIN's stores,
  even when a lane is focused) is re-pointed at the **active** target:
  `transcript->activeBuf().contentHeight()` and `transcript->activeOffset()`.

A small pure helper (`src/tui/viewport_geometry.h` — the builder may name
it differently) holds the formulas so they can be pinned:

```cpp
namespace nexus {
/// The pin target: the content's last row sits ONE row above the input
/// line (the operator's 2026-10-18 ruling). 0 when everything fits.
int tailOffsetFor(int contentHeight, int viewportHeight);
/// Clamp an offset into [0, tailOffset].
int clampOffset(int offset, int contentHeight, int viewportHeight);
}
```

### 4. Per-block thought disclosure

A parked thought row is currently a plain `Paragraph`: only `/thinking`
opens it, and it opens **every** block in **every** target at once.

- `ThinkBlock` (`src/tui/paint_target.h`) gains the block's own state:
  `std::string title; double dur = 0; bool expanded = false;` (the summary
  string is still stored, but the header is now **rebuilt** from the title +
  duration instead of byte-flipped).
- The parked block's paragraph is created as a `ClickableParagraph` (the
  app-side widget in `src/tui/clickable_paragraph.h` — the same widget the
  tool-result rows use). The live trio's body paragraph is created through
  a `clickable` variant of `appendPara`; its `on_activate` is attached at
  **park** time (the block's identity exists then).
- The click toggles **that block**: `expanded = !expanded` → rebuild the
  paragraph's styled text (the header with the `+`/`-` marker + the body
  when expanded) → `fitPara` → `markDirty`.
- The click must resolve the **owning** target (the same rule as
  `toggleResult`: a lane's row is clicked long after the lane's event, when
  `curTarget` is the main). The closure captures the owning
  `PaintTarget*` (stable — the lane map is node-based) and the paragraph
  pointer, and looks the block up in the owner's `collapsedThink` at click
  time.
- `/thinking` remains the **master**: it sets every block's `expanded` in
  every target (the existing `flipParked` loop, extended to write the flag
  and to rebuild through the shared builder) and toggles the live block's
  body through the existing live path. **After a master toggle, individual
  blocks may diverge** (a click toggles one block only); the next
  `/thinking` re-syncs every block. The master is a *mode*, not a lock.
- The per-block expansion is **UI state, not persisted**: there is no
  transcript event for a click (a click would otherwise write to the
  session log). Replayed blocks (replay, resume, a session switch) start
  **expanded iff the master mode is on** — which is exactly today's replay
  behavior (`buildThinkHeaderDone(title, dur, showThinking)`).
- The **canonical expanded body is the title-stripped body** — the same
  `reasoningSummary` split the live park uses (`title` = the leading bold
  block, `body` = the remainder). The block keeps the raw text and
  re-derives the split, so the live park, the replay and the click all
  render the same body.
- The rebuild is a pure function (unit-pinned):

```cpp
namespace nexus {
/// The parked thought block's text: the settled header (the +/- marker
/// follows `expanded`) plus the body when expanded.
StyledText buildThinkBlockText(const std::string& title, double dur,
                               const std::string& body, bool expanded);
}
```

- The **live** (still streaming) block is **not** clickable — `/thinking`
  governs it. (My call; see below.)

### 5. Alt-arrow decoding — a LIBRARY patch, landed upstream first

Two encodings exist for Alt+arrow:

- **CSI form** (`ESC [ 1 ; 3 A`): the parser already decodes it
  (`key = 1065`, `alt = true`) ✓ — no change needed.
- **Meta form** (`ESC ESC [ A`): the parser does **not** deliver it as an
  Alt-modified cursor key. Our vendored base (`d7a4d0b`) emits `Alt+ESC`,
  then `[`, then `A` as three key events; upstream HEAD (after its Oct-17
  "Escape followed by mouse report" fix, #8) emits a standalone `Escape`
  and then a **plain** arrow (`alt = false`). Either way the Alt modifier is
  lost.

**The operator's rule (2026-11-20): this belongs to the library, not to the
app.** "We want patch from upstream — if we revendor or patch later, app
code would become unnecessary." So the change is made **in the TUI
library**, and the app carries **no** workaround: it reads `event.alt` and
nothing else. A later re-vendor (upstream has 5 commits past our base,
including a 549-line parser rewrite) then either carries the fix (if
upstream has landed it) or re-applies our fork entry — and the **app code
does not change either way**.

**We cannot push to `jonoton/cpp-tui`** (verified: SSH authenticates as
`x1bncwn`, and the push is denied; there is no `x1bncwn/cpp-tui` fork, and
no HTTPS credentials). So the change lands in **our fork**
(`third_party/nexus-tui/nexus_tui.hpp`) and is **staged for upstream**:
the `third_party/nexus-tui/README` entry records the upstream intent (the
exact behavior change, the upstream commit/PR it would become, and that it
is upstream-superseded once landed). The local upstream clone
(`~/claude/cpp-tui`) may carry the same change as an **unpushed** commit,
so the upstream PR is ready when rights exist — nothing is published from
this session.

**The patch (`VTParser`, in the vendored `third_party/nexus-tui/`):** the
Escape state tracks how many ESC bytes are pending (`esc_count_`) and
whether the sequence is **meta-prefixed**:

- On a **second** ESC, the parser does **not** emit the first ESC yet. It
  waits: if the next byte starts a sequence (`[` or `O`), the two ESCs were
  the **meta prefix** → the sequence is parsed with `alt = true` and **no
  Escape event is emitted at all**.
- **The event sequence for `ESC ESC [ A` is exactly one `Alt+Up`** — no
  standalone Escape before it. This matters: the app's Escape handler
  cancels the running turn / leaves the lane, so a stray Escape would eat
  the gesture (the builder check caught this).
- If the next byte is **not** a sequence start, the pending ESC is emitted
  as a standalone Escape (key 27, `alt = false`) and the byte is parsed
  with the classic **Alt + key** semantics (so `ESC ESC x` is still
  Escape, then Alt+x).
- On the **flush** (the reader's 50 ms grace period), a pending ESC is
  emitted as a standalone Escape — one per flush, so `ESC ESC` still
  yields **two** Escape events (the double-Esc interrupt survives: Esc,
  Esc kills a running turn).

**How this differs from upstream's #8:** upstream emits the first ESC
**immediately** when the second arrives (the meta prefix then yields a
plain arrow). Our semantics **defer** that decision so the meta prefix can
consume both Escs. The difference is deliberate and must be recorded in the
fork's `README` entry (and in the upstream PR, when rights exist): the
deferred form is the one that makes `Alt+arrow` usable as a binding.

**The vendored mirror** (`third_party/nexus-tui/nexus_tui.hpp`): the same
semantics, written against our base (which also needs upstream's #8
behavior — the second ESC must not become `Alt+ESC`). Every fork patch
lands in `third_party/nexus-tui/README` with its reason and is marked as
**upstream-superseded** so the next re-vendor drops it.

**The app's part is policy only**: the key map (§1) reads `event.alt`. No
meta-prefix state machine, no `Alt+ESC` binding, no byte-level special
cases in `src/main.cpp`.

### 6. What the operator sees

The main view, unchanged:

```
 ⠋  qwen3-coder · 44.5K/1M 22%  · ↓ 2 subagents
```

A lane focused — the gauge is the **child's**, the nav segment names the
lane:

```
 ⠋  qwen3-coder · 12.3K/1M 12%  · viewing audit-the-auth — Esc to return
```

The picker (the lane dashboard):

```
 subagents — Enter focuses, Esc closes
 > audit-the-auth          12.3K/1M 12%
   fix-the-tests            4.1K/1M  4%
```

A parked thought row, closed and open (the same in the main and in a lane):

```
∴ ± Thought: checking the auth path · 4s
∴ - Thought: checking the auth path · 4s
  the body renders here when the block is open
```

### 7. The tests (the pins)

Pure logic only; each is registered in `tests/CMakeLists.txt`:

- `tests/test_lane_keys.cpp` — the key map: the plain arrows → `None`;
  the Alt family → their actions; Alt+→ on the main → `OpenSubagentPicker`
  and in a lane → `NextLane`; Ctrl+anything → `None`. Plus the meta-prefix
  state machine: `Alt+ESC` + `[` + `A` → Alt+Up; a stray `[` → no action;
  the state expires.
- `tests/test_viewport_geometry.cpp` — `tailOffsetFor` / `clampOffset`:
  the `+1` blank window; the clamp equals the pin target; the empty-content
  case.
- `tests/test_think_disclosure.cpp` — `buildThinkBlockText`: the `+`/`-`
  marker follows the block's own `expanded`; the body rides only when
  expanded; the master toggle flips every block.
- `tests/test_child_usage.cpp` — the gauge's formatting from a
  `UsageSnapshot` (the `K`/`M` compaction, the `%` clamp, the unresolved
  window's `?`) — the same formatting the status bar uses, extracted into a
  pure helper so it can be pinned.
- `tests/test_vt_parser_alt.cpp` — the library patch (§5), against the
  **vendored** header (`third_party/nexus-tui/nexus_tui.hpp` is includable
  from a test — `tests/test_clickable_paragraph.cpp` already does it):
  - `ESC ESC [ A` → **exactly one** event: `key 1065`, `alt = true` (and
    **no** standalone Escape — the gesture must not cancel the turn);
  - `ESC ESC [ B/C/D` likewise; `ESC [ 1 ; 3 A` (the CSI form) → `key
    1065`, `alt = true`;
  - a lone `ESC` still flushes as key 27;
  - `ESC ESC` (no sequence) → **two** Escape events (one per flush) — the
    double-Esc interrupt survives;
  - `ESC x` → `key 'x'`, `alt = true` (the classic Alt+key, unchanged).

### 8. The live proof

The fake server's `MODE=sublanenative` (a fresh server process per run)
drives a child lane with reasoning + tool calls. Under `tmux`:

1. Alt+→ from the main → the picker opens (the plain ↓ no longer does).
2. Enter → the lane is focused; the status gauge shows the **child's**
   numbers, not the parent's.
3. Alt+↑/Alt+↓/Alt+PgUp/Alt+PgDn/Alt+Home/Alt+End → the lane scrolls and
   pins; the plain ↑↓ reach the input line (the caret moves).
4. The wheel and a drag over the lane → the lane scrolls (the follow
   breaks); a drag released at the bottom re-arms it.
5. A click on a parked thought row → that block opens; a second click
   closes it; Ctrl+T → every block in the main and the lane flips.
6. A click on a tool-result row → the lane's result expands (the existing
   parity, re-verified).
7. The **Alt path** is proven in the terminal that sends it: the CSI form
   (`ESC [ 1 ; 3 A`) works today; the meta form (`ESC ESC [ A`) works after
   the library patch. Whichever the operator's terminal sends is the one
   that gets exercised in the capture (both are pinned by the unit test).

The panes are captured under `/tmp/opencode/lane-view/` and eyeballed
before the commit (the house rule for `src/main.cpp` changes).

## The builder check (2026-11-20)

A fresh reviewer read this doc against the code and reported ten open
questions. Their disposition:

**Answered by the project (folded into the sections above):**

1. *The event sequence for `ESC ESC [ A`* → **exactly one `Alt+Up`, no
   standalone Escape** (§5) — the parser defers the Escape decision so the
   meta prefix consumes it; `ESC ESC` still yields two Escapes.
2. *What plain ↑/↓ do in the prompt* → the app's job is to stop eating the
   arrows; the `Input`'s behavior is the library's (§1). No history in this
   bundle.
4. *The `ChildUsage` payload* → the **whole `UsageSnapshot`** (§2c).
5. *Usage before any activity* → buffered per session and applied when the
   lane is created; no phantom lane (§2d).
6. *`/thinking`: master or one-shot* → a **master mode**: it re-syncs every
   block; afterwards blocks may diverge; the next `/thinking` re-syncs
   (§4).
7. *Does per-block expansion survive replay?* → **no** — it is UI state;
   replayed blocks start expanded iff the master mode is on (§4).
8. *Must the wheel be rerouted to the active lane?* → **yes** — and it is a
   **real bug today**: the base class moves its own `scroll_offset`, so the
   wheel scrolls the main's hidden offset while a lane is focused (§3).
   Wheel-up breaks the follow; a wheel-down at the tail re-arms it (today's
   semantics).
9. *Who owns the picker's arrows?* → the **app's registered keys**; the
   dialog's own arrow branches are removed so one press moves one row
   (§1).
10. *The canonical expanded body* → the **title-stripped** body (the same
    `reasoningSummary` split the live park uses) (§4).

**Settled by the builder's own judgment (marked in the doc):** the pure
helpers' names and placement, the `applyViewAction` dispatcher's home, the
status-bar string, the implementation order.

**Still the operator's — RESOLVED (2026-11-20):**
- The **re-vendor's scope**: after this bundle **and** after the operator's
  live test of it.
- The `Input`'s **prompt history / vertical caret**: the **next bundle**
  (a library-first change when it happens).

## My calls (the builder need not ask)

- Plain PgUp/PgDn/Home/End **stay** bound to the focused view (the `Input`
  never used them) and the Alt variants are added beside them. Only the
  **arrows** move to the input, exactly as the operator ruled.
- A parked thought block toggles on a click **anywhere in the block** (the
  same trade-off the tool-result rows already make: no text selection
  inside a clickable block).
- The live (streaming) thought block is not clickable; `/thinking` governs
  it.
- **The Alt/meta decoding is a library patch, not app code** (the
  operator's rule, 2026-11-20): it lands in the vendored fork with a
  `README` entry recording the upstream intent, and the app keeps no
  meta-prefix state machine — which also protects the double-Esc interrupt
  path.
- A lane with no usage yet shows the unresolved-window form (`?`), not a
  zero.
- The child's usage is **not** seeded from the child's persisted KV at lane
  creation (the gauge fills in on the child's first request).
- The per-block expansion is UI state (not persisted); `/thinking` re-syncs
  every block and blocks may diverge afterwards.
- The app's registered keys own the picker's arrows (the dialog's own
  arrow branches go away).
- The wheel is handled by `TailScroll` against the **active** target (the
  base class must not move its own offset behind the lane's back).
- The upstream-ready commit is **staged, not pushed** (no push rights; the
  fork's `README` records the upstream intent).

## What's left to the builder

- The exact file names for the new pure headers (`lane_keys.h`,
  `viewport_geometry.h`, the thought-block builder) and their placement
  under `src/tui/`.
- Where the `applyViewAction` dispatcher lives in `src/main.cpp` and how it
  reads the active target.
- The exact status-bar string for a focused lane (the nav segment already
  says "viewing <label> — Esc to return"; the gauge slot is reused).
- Whether the picker rows carry the per-child gauge (a convenience — drop
  it if it complicates the picker).
- The order of the implementation steps (the plan's call), provided the
  RED-first test discipline and the canonical gate are respected.
- The upstream commit's exact shape (message, whether it also carries the
  SS3/Home/End additions upstream already made) and **whether an unpushed,
  upstream-ready commit is staged** in the local clone (`~/claude/cpp-tui`)
  for a PR when write rights exist (nothing is pushed from this session).

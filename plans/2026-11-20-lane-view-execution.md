# The execution record — plan: plans/2026-11-20-lane-view-plan.md

<!-- The durable copy of the SDD ledger (.superpowers/sdd/2026-11-20-lane-view-plan/).
     The scratch workspace is deleted once the final review is clean; this file keeps
     the rulings, the RED/GREEN evidence and the live proof in the repo (the
     durable-markdown convention). -->

Spec: plans/2026-11-20-lane-view-design.md (approved by the operator 2026-11-20).
Executor: inline (superpowers:executing-plans) — the operator chose inline execution:
no per-task implementer/reviewer subagents, ONE fresh-context whole-branch review at
the end.
Branch: `feature/single-child-path` (the merge stays with the operator:
`git merge --ff-only feature/single-child-path`).

## The task map

| Task | What | Commit | Gate |
|---|---|---|---|
| 1 | the library — the Alt/meta decoding in the vendored TUI | `ce5f626` | 50/50 |
| 2 | the key map — the input owns the plain arrows, Alt owns the lanes | `e84ccb5` | 51/51 |
| 3 | the per-child usage channel + the focused lane's gauge | `e75e867` | 52/52 |
| 4 | the lane's viewport — the wheel moves the lane, the pin is exact | `e3bf0bd` | 53/53 |
| 5 | the thought blocks — each parked row opens its own body | `0b65e96` | 54/54 |
| 6 | the live proof + the ledger + the operator's 2026-11-21 fixes | (this commit) | 55/55 |

The upstream-ready library commit: `55bc3a4` on `~/claude/cpp-tui`
(branch `feature/meta-alt-keys`) — **staged, NOT pushed** (verified: the branch has no
upstream tracking; no remote branch contains it). The vendored fork's delta contract:
`third_party/nexus-tui/README` entry 12.

## Workspace / isolation

- The implementation runs in the isolated worktree
  `/home/x1bncwn/.local/share/opencode/worktree/17aff4/single-child-path`; the
  operator's live app runs on the main tree (`~/claude/nexus-agent`) and is never
  touched.
- Two build dirs: `build-fix/` for the RED-first iteration, `build/` for the canonical
  gate (`--clean-first` before every commit — the house rule).
- The live rig (`/tmp/opencode/lane-view/`) uses its OWN db
  (`lane-view.db`) — the production DB is never touched.

## Pre-flight scan (the shared interfaces)

| Pair | Produces | Consumes | Finding |
|---|---|---|---|
| T1 -> T2 | the parser's `event.alt` on the arrow codes (1065–1068, 1001–1004) | T2's registrations (alt=true) | Consistent — `register_key` matches on (key, ctrl, alt, shift); the app needs no parser-side knowledge and no app-side meta state machine. |
| T2 -> T4 | both edit `scrollBy` | the clamp's target | Sequential, not a conflict — T4 replaces the clamp in place. |
| T3 -> T6 | the gauge's text (`formatContextGauge`) + the lane snapshot | T6's live proof | Consistent — one `UsageTotals` struct (the deliberate deviation below). |
| T4 -> T5 | T4 re-points the `/thinking` clamp at the active target | T5 rewrites what `/thinking` rebuilds | Sequential — the clamp stays where T4 put it. |

## Rulings (execution-time decisions)

### Task 1 — the library patch

- **The buffer normalization happens at the Escape→CSI/SS3 TRANSITION** (one call
  site), not at the sequence's final byte: the parsers strip a fixed prefix length
  (`parseCSI` "ESC [", `parseSGR` "ESC [ <"), so normalizing once before any parser
  sees the buffer covers all of them uniformly. Same behavior, one place to get wrong
  instead of three. *Cost if wrong: none observable — the test pins the outcome, not
  the call site.*
- **The "is this a cursor key" test is "the parsed event is a Key with a known key
  code"**, not the plan's hand-written list of finals. The plan's list was WRONG about
  the parser's own table (`~` with p1 5/6/3/2 maps to PageUp/PageDown/Delete/Insert;
  everything else yields `key = 0`). Following the parser's table avoids a list that
  drifts from it. *Cost if wrong: an unknown CSI final would carry alt = true.*
- **Two cases beyond the plan's nine**: the mouse report's coordinates (x/y) and the
  FRAGMENTED meta form (the reader's 50 ms flush lands between the two ESCs). The
  second found a REAL DEFECT in the plan's flush spec — the buffer must be normalized
  after a flush, or the sequence that follows a mid-sequence flush loses its key code.
  Fixed in `flushEscape`. *Cost if wrong: an Alt+PageUp typed within 50 ms of a stray
  Escape would have been silently dropped.*
- The two normalization pins were proved to have TEETH by a mutation check (the
  normalization call disabled → the test red on exactly the mouse coordinates and the
  PageUp key code; restored → green).

### Task 2 — the key map

- **`applyViewAction` is defined AFTER `openSubagentPicker`**, not "next to the
  existing `scrollBy` lambda" as the plan said: it dispatches `PrevLane`/`NextLane`/
  `OpenSubagentPicker`, and a lambda body can only name variables declared BEFORE it.
  The plan's placement does not compile. *Cost if wrong: none.*
- **The plain ←/→ registrations were REMOVED** instead of replaced with empty
  picker-only handlers — an UNREGISTERED key skips the app's callback entirely and
  reaches the focused Input (the same outcome as an empty handler, with less code).
  The plain ↑/↓ registrations stay (they ARE the picker's row navigation — the only
  owner of it now).
- `scrollBy` KEEPS its picker early-return, so the plain PageUp/PageDown behavior with
  a picker open is unchanged. The Alt family also routes through `scrollBy`, so an
  Alt+Up with a picker open moves the picker's selection — an acceptable modal
  behavior.
- Verified in the code (not just by reading): the transcript cannot swallow the plain
  arrows (`transcript->focusable = false`, every row widget non-focusable), the Input
  handles ←/→/Home/End for the caret and ignores ↑/↓, and the picker drops the
  Input's focus.

### Task 3 — the usage channel

- **`publishUsage_()` reads the window as the MEMBER `config_.maxContextTokens` inside
  its lock scope** — never through `getMaxContextTokens()` (that accessor takes
  `mutex_` itself and `std::mutex` is not recursive → **deadlock**). *Cost if wrong: a
  hard hang on the first usage report.*
- **`noteUsage_`'s body goes into an explicit block** so the lock guard's scope ENDS
  before `publishUsage_()` — the sink must never run under `mutex_`.
- **The `ChildUsage` handler does NOT post again** — the sink's event switch is
  already inside the sink's `app.post`, so the case runs on the UI thread. The plan's
  nested `app.post` (a frame of lag) was dropped and the plan corrected in place.
- **The `ChildUsage` handler calls `setStatus(...)` after it stores the snapshot** —
  the 250 ms `uiTick` refreshes the status bar only while something is RUNNING, so a
  SETTLED child's last snapshot would sit unpainted until an unrelated event
  refreshed the bar. *Cost if wrong: a stale gauge on a settled lane.*
- The gauge's text moved VERBATIM into `src/tui/context_gauge.h` so it can be pinned
  without a terminal; the status bar keeps the color rule.

### Task 4 — the viewport

- **The wheel's MOVE stays bounds-gated** (the pointer must be over the transcript),
  but the follow-break (wheel-up) and the bottom-release re-arm stay UNgated, exactly
  as before. The re-arm's check moved to AFTER the move (landing on the tail re-arms
  — that is the gesture's meaning).
- **The `/thinking` collapse's stale-offset clamp clamps EVERY view against ITS OWN
  rows** (the main + each lane): the toggle rebuilds EVERY target's parked blocks, so
  EVERY view's content shrank; clamping only the focused view would leave the other
  lanes stranded. The plan's `activeBuf().contentHeight()` was also rejected — it is
  the LAYOUT-time height (stale by exactly the amount the collapse removed).
- `TailScroll::setActiveLane` did NOT grow an "active target" pointer — the clamp walks
  the app's own view stores.

### Task 5 — the thought blocks

- **The parked row's body is the title-stripped split of the raw text EVERYWHERE**
  (the park, the replay, the per-block click, the `/thinking` master). The old
  `flipParked` rendered the RAW text as the body, so the expanded body painted the
  title a SECOND time. *Cost if wrong: the title appears twice in an expanded block.*
- **The live body paragraph is born CLICKABLE** and the toggle handler is attached AT
  THE PARK (before it there is no block to toggle). The handler captures the OWNING
  target's pointer + the paragraph pointer; the lane map is node-based and lanes are
  never erased, so the owner pointer is stable.
- **The test pins the split's verbatim behavior** — the body's LEADING whitespace
  survives. The first draft of the test expected a trimmed body; the implementation is
  the historical lambda moved as-is (the plan's "moved verbatim" contract), so the TEST
  was corrected, not the implementation.

### Task 6 — the live proof + the operator's 2026-11-21 findings

- **THE PER-BLOCK CLICK WORKS FOR THE PARENT AND FOR THE LANES** — the live proof
  (cap-07/08/23) shows both toggling on a click. The earlier "dead click" was a RIG
  DEFECT, not an app defect: the rig sent the SGR mouse sequence byte-by-byte via
  `tmux send-keys -H`, and the bytes never assembled into a mouse report (the app saw
  no mouse event at all — proven: the input's caret did not move either, and the wheel
  did nothing). Delivering the sequence as ONE literal string fixed it. *Cost if wrong:
  none — the app's behavior was correct.*
- **THE STATUS BAR'S TRAILING SPACES ARE GONE** (the operator's 2026-11-21 ruling:
  "remove a trailing space, not add spaces"). The gauge's text and the "ctrl+p
  commands" hint each lost their trailing pad, so both sit one cell further right —
  the hint flush against the bar's right edge. The change lives in the PURE helpers
  (`formatContextGauge`, `statusFit.h`'s `statusHintFull`/`statusHintCompact`) so it
  is pinned without a terminal. *Cost if wrong: the bar's right cluster shifts one
  cell — cosmetic only.*
- **THE HELP TEXT IS EXTRACTED AND PINNED** (`src/tui/help_text.h`): it claimed
  "Up/Dn/PgUp/PgDn scroll" after the plain arrows moved to the input line (a lie),
  and the Alt bindings were advertised nowhere. The keys line now states what the map
  does — the plain PgUp/PgDn/Home/End still scroll, the Alt family owns the views, the
  plain arrows are the caret — and it says that **Alt+← from the main is a no-op**
  (by design: there is no previous lane; a silent no-op reads as a broken binding).
  *Cost if wrong: the palette advertises a binding the map does not have — the exact
  defect this fixes.*
- **A BOTTOM PAD ROW under the status bar** (the operator's 2026-11-21 ruling): the
  bar no longer hugs the terminal's last row, so the soft keyboard's hidden inset
  cannot obscure the gauge or the hint. The pad is transparent (the terminal's own
  background — air, not a band). *Cost if wrong: one row of the transcript is shorter.*
- **THE STALE E2E SCRIPTS WERE UPDATED TO THE ALT PROTOCOL**
  (`e2e_subagent_lane.sh`, `e2e_subagent_lane2.sh`): the ctrl+x leader is gone and
  the plain arrows belong to the input, so both scripts would have failed as written.
  They now send `M-Right` (the picker) + `Enter` (focus) and `Escape` (back to the
  parent). *Cost if wrong: none — the scripts asserted pane content, not gestures.*
- **THE MULTILINE INPUT BLOCK IS THE NEXT BUNDLE** (the operator's 2026-11-21
  "consider" item): an opencode-style input block (a framed, multi-row input with the
  info rows under it) is an `Input` subsystem change, and the approved plan defers the
  Input's history/vertical caret to the next bundle. It is recorded there with the
  shape it should take. *Cost if wrong: the bottom panel stays one row until the next
  bundle — the operator's phrasing was "consider", and the spacing/pad rulings (done
  now) deliver the immediate part.*

## The final review (the whole branch) and its fix pass

A fresh-context reviewer (a subagent, the one fresh seat this inline run buys) read the
package `review-36d6174..cef4974.diff` — the bundle's 7 commits — against the plan, the
approved design (the binding authority), this record and the ledger. Verdict: **not
ready to merge** — two IMPORTANT defects (both in the vendored parser patch) and three
MINOR findings.

The reviewer's Strengths: the UI-thread discipline (every agent event is marshalled
through the sink's own `app.post`), the usage publishing's lock discipline (the snapshot
and the sink are copied under the mutex, the sink runs after the lock is released), the
thought-block ownership (the handler carries the owning target and resolves the block by
paragraph identity), the active-lane wheel fix (the base class's own `scroll_offset` is
never touched), the pure helpers' coverage, and the buffered usage before any activity.

### The two IMPORTANT findings — both CONFIRMED, both regressions this bundle introduced

1. **The pending-Escape accounting conflated a sequence introducer with a standalone
   Escape.** The first cut counted the ESC bytes (`pending_escapes_`) and flushed on the
   COUNT. Upstream's rule is the opposite: the flush only ever speaks for an Escape that
   is still WAITING for its sequence, and it returns early in the bracketed-paste mode.
   The consequences (reproduced with a scratch probe before any fix):
   - a **phantom Escape** after every completed sequence ("ESC [ A", a mouse report) —
     a stray Escape cancels the running turn and leaves the focused lane, the exact
     failure the Alt work exists to prevent;
   - the **bracketed paste broke**: the paste start produces no event of its own, so the
     reader's 50 ms grace expires right after it — and the flush reset the parser out of
     the paste mode, so the pasted bytes arrived as ordinary key events instead of ONE
     Paste event.
2. **"ESC ESC x" contradicted the binding design §5** ("the pending ESC is emitted as a
   standalone Escape ... so `ESC ESC x` is still Escape, then Alt+x"): the implementation
   emitted only the Alt+x and dropped the Escape. The implementation plan carried the
   same contradiction — the plan is corrected in place (the spec is the authority).
   The reviewer's second point (the "two Escapes" claim was only reachable by calling
   `flushEscape()` twice by hand) is answered by the queue: the second Escape is
   QUEUED, and the reader takes a queued event before it reads new input.

### The fix pass (one pass, TDD)

| Finding | Fix | RED → GREEN |
|---|---|---|
| the Escape accounting | a COMPLETED sequence owes NOTHING; the paste mode survives the flush; the held user Escapes are counted apart from the sequence introducer; the events that follow another are queued | `test_vt_parser_reader` (7 failures) + `test_vt_parser_alt` (6 failures) → GREEN |
| "ESC ESC x" | Escape, then Alt+x (the design §5) | 6 failures → GREEN |
| the help omits four Alt bindings (**re-graded IMPORTANT**: the same lie the operator reported) | every registered Alt binding is named | 4 failures in `test_help_text` → GREEN |
| the click callback's self-retaining cycle (**re-graded IMPORTANT**: an unbounded retention) | the new `attachSelfClick` helper holds a `weak_ptr` | a compile error (the helper did not exist) → GREEN (`test_clickable_paragraph`: 10 cases) |
| the stale gauge comment + the free-form comment banner (MINOR) | the comment states the trailing space is GONE; `help_text.h` uses the Doxygen banner | (comment-only) |

The upstream mirror carries the corrected semantics: the staged (unpushed) commit
`~/claude/cpp-tui` `feature/meta-alt-keys` was amended from `bb92953` to **`55bc3a4`**
(same branch, still no upstream tracking, no remote branch contains it). The mirror was
verified with the same scenarios (a scratch probe against `cpptui.hpp`: all 7 cases pass).

The live proof was RE-RUN after the parser fix, and it gained the **bracketed-paste**
case (cap-22): the paste start, a 400 ms gap (the reader's grace expires), then the
body — the lane STAYS focused (no phantom Escape), the pasted text lands in the input as
one paste, and the NEXT Esc still leaves the lane (the binding is intact). Every Alt
proof (the picker, the lane switch, Alt+Up/Down/PgUp/Home/End, the wheel) is unchanged.

## The deviations (deliberate, from the plan)

- **One `UsageTotals` struct, not two** (the spec's duplicate `UsageSnapshot`): the
  child's counters and the parent's are the same shape, so a second struct would be a
  second truth. `UsageTotals` gained `maxContextTokens`.
- **No per-target content-height store**: the viewport's `content_height` IS the
  active target's measured height — the target swap re-measures it. A second store
  would be a second truth that can drift.
- **The upstream library patch lands in the vendored fork** (`third_party/nexus-tui/`)
  with a README entry — never as an app-side workaround (the operator's ruling: "we
  want patch from upstream; if we revendor or patch later app code would become
  unnecessary").

## The CORRECTION of this plan's planning-time finding

The plan claimed a pre-existing off-thread widget mutation (the `ChildActivity` →
`childPaint`, `ToolCallStart`/`ToolCallEnd`, `JobSettled` and `AskQuestion` cases
mutating widgets from the worker thread without `app.post`). **Verified during Task 3:
that reading was WRONG** — the sink's event switch is posted as a whole
(`src/main.cpp`, `app.post([...]{ switch (ev.type) { ... } })`), so every one of those
cases runs on the **UI thread**. There is NO off-thread defect to report and nothing
to defer: the operator's "report, do not fix" ruling has no subject. The plan file was
corrected in place (committed with Task 3) and this record repeats the correction.

## The live proof (the evidence)

The rig: `/tmp/opencode/lane-view/` (`start.sh`, `drive.sh`, `PROOF.txt`,
`cap-00..cap-29-*.txt`). The fake server's `sublanenative` mode drives TWO children
(a foreground one and a `background:true` one) with per-child usage (45K vs 60K) and
titled reasoning, so every lane-view behavior has an unambiguous observation.

The headline proofs (the full transcript: `/tmp/opencode/lane-view/PROOF.txt`):

| Behavior | Capture |
|---|---|
| Alt+Right from the main opens the picker (the plain Down does not) | cap-03 |
| the focused lane shows the CHILD's gauge + description | cap-04 |
| the lane's spinner keeps ticking while the parent's turn is over | cap-05/06 |
| a click opens/closes the lane's own parked thought row | cap-07/08 |
| Ctrl+T re-syncs EVERY block in EVERY view | cap-09, cap-26/27/29 |
| Alt+End/Up/PgUp/Home/Down scroll the focused lane exactly | cap-11..15 |
| the wheel moves the LANE (three rows per notch), not the hidden main | cap-16/17 |
| the plain arrows reach the input; the caret moves | cap-18/19 |
| Alt+Right/Left walk the siblings; the gauge + description repaint | cap-20/21 |
| **the bracketed paste survives the grace flush (the lane is NOT left)** | **cap-22** |
| Esc returns to the parent; the parent's gauge returns | cap-23 |
| the PARENT's parked thought row toggles on a click | cap-24 |
| the Ctrl+P palette advertises the real bindings | cap-25 |
| the status bar's gauge + hint sit flush right; one pad row below | every capture |

(The capture numbers above are the POST-FIX set: the reviewer's fix pass
re-ran the rig and inserted the bracketed-paste proof, so the set is
cap-00..cap-25.)

## The three live-proof defects this bundle found (and fixed)

1. **The gauge + the lane description did not repaint on a focus change** — the
   status bar refreshed only while something was RUNNING. Fixed with the
   `refreshStatus` hook (`applyFocus` → `setStatus`) + the pure
   `formatFocusedGauge` helper.
2. **The lane's parked blocks re-parked the WHOLE accumulated reasoning** (3 rows for
   2 segments, the wrong title) — the lane's segment text now accumulates its deltas
   (`live.reasoning += ev.text`) and the Text case no longer assigns it.
3. **The 250 ms tick was disarmed by the parent's `BusyChanged "0"`** — the spinner
   froze in a still-running lane. Fixed with `syncTick()`/`anyLaneBusy()`: the tick
   stays armed while ANY lane runs.

## The evidence (the gates)

- The canonical gate before every commit:
  `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`.
- The task gates: 50/50 (T1), 51/51 (T2), 52/52 (T3), 53/53 (T4), 54/54 (T5),
  **55/55 (T6)** — the new suite is `help_text` (the advertised bindings); the
  `status_fit` + `child_usage` suites were re-pinned (the trailing-space removal),
  not added — the `add_test` count at HEAD was 54, so T6 adds exactly one entry.
- **The FIRST T6 gate run went RED on `subagent` — a RIG-caused collision, not a
  code regression.** The live rig's fake server (PID 6483) was still holding port
  8091 when the gate ran; `test_subagent` spawns its OWN fake server on that
  exact port (`tests/test_subagent.cpp:627`), so the bind failed with "Address
  already in use", the child's tool result came back empty, and the assertion
  `ext.find("Tool ran.")` failed. The evidence: the gate's `LastTest.log` carries
  the child's server traceback, and `subagent` PASSED (246 s) as soon as the
  stray rig server was killed. The rig now cleans up after itself (its
  `drive.sh` kills the fake server + the tmux socket at the end of the run) —
  a rig must not outlive its own run and poison the suite. No app code changed.
- The upstream-ready library commit: `55bc3a4` (staged, NOT pushed) — it was
  `bb92953` until the final review's fix pass amended it (the corrected Escape
  accounting).

## The operator's rulings (the open ones)

- **The re-vendor happens AFTER this bundle AND the operator's live test** — the
  vendored fork's patch (entry 12) is the delta to carry upstream.
- **The Input's prompt history / vertical caret: the next bundle.**
- **The multiline input block (the opencode-style input with the info rows under
  it): the next bundle** — this bundle delivers the immediate part of the bottom
  panel (the spacing + the pad row).
- **The merge stays with the operator**: `cd ~/claude/nexus-agent && git merge
  --ff-only feature/single-child-path`.

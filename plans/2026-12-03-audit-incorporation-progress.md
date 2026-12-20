# Audit incorporation ledger — 2026-12-03

Source audit: `plans/2026-12-03-audit-recent-changes.md` (the live agent's
read-only audit of the 12-commit series + the working tree).

Rule: **verify before incorporating.** Every item below records the
verification evidence, then the change. No commits (operator decides).

## Status

| # | Sev | Item | Owner | Status |
|---|---|---|---|---|
| 1 | P1 | Ghost Enter fires the picker's first row (`/sessions`, `/theme` apply instantly) | me | **fixed** (single-gate `PickerActivation::allowAction()`; live battery green) |
| 2 | P1 | `test_picker_activation.cpp` pins a dispatch order the fork does not have | me | **fixed** (fork-linked probe: RED → GREEN) |
| 3 | P2 | Explicit `Release` build → `-DNDEBUG` silences the assert-only tests | agent A | **fixed** (`-UNDEBUG` in `tests/CMakeLists.txt`; verified across 125 object rules) |
| 4 | P2 | `AGENTS.md` + `stall_clock.h` describe the appdata watchdog wrongly | agent B | **fixed** (both now say: touched on ANY byte off the wire; `foldSseEvent` does NOT touch it) |
| 5 | P3 | Tracked plugin binaries stale vs the `-O3` default (policy + note) | agent B | **policy added**; binaries still unstaged (rebuild owed) |
| 6 | P3 | `.gitignore` misses `build-*/`, `gmon.out`, loadtest catalog cache | agent B | **fixed** (`build-*/`, `gmon.out`, `scripts/loadtest/*.models.json`, `docs/`) |
| 7 | P3 | `AGENTS.md` stale facts (test count, deleted `listApiKeys`) | agent B | **fixed** (68 binaries / 69 CTest entries; the stale sentence deleted) |
| 8 | P3 | No live-battery evidence for the status rail / hint / lane segment | me | pending (live harness) |
| 9 | P4 | `Paragraph::line_count()` has no unit pin | agent A | **fixed** (case 9: the painted rows are the oracle; mutation-verified) |
| 10 | P4 | Lane count vs lane order coupled only implicitly | agent A | **fixed** (`laneCount == laneCycleOrder().size()`; mutation-verified) |

### Agent A's audit claims — all three CONFIRMED

* **#3 (P2-1)** — `-DNDEBUG` really reached the test targets under an
  explicit `Release`/`RelWithDebInfo` configure: the built binaries
  contained **zero** `__assert_fail` references (the asserts compiled to
  no-ops). 346 `assert()` calls across 8 assert-only files. The fix is one
  `add_compile_options(-UNDEBUG)` block in `tests/CMakeLists.txt` (before
  every `add_executable`, so it covers all 125 test object rules) — the
  runtime targets keep their `NDEBUG`. **A stale root-`CMakeLists.txt`
  comment remains** (it says the tests "never receive `-DNDEBUG`"; they
  do receive it and `-UNDEBUG` strips it) — a one-line follow-up for
  whoever owns that file.
* **#9 (P4-1)** — no test in the tree called `Paragraph::line_count()`.
  The measurement cache and the render cache are genuinely separate; a
  fuzz of both against each other (400 trials × 12 append-only steps)
  found 0 mismatches, so the new pin is a regression guard, not a bug
  report.
* **#10 (P4-2)** — no test crossed `lane_status.h` and `lane_nav.h`. The
  new pin asserts `laneCount == laneCycleOrder().size()` on a mixed
  3-live/2-settled lane set.

### Agent B's audit claims — two of four sub-claims WRONG

* **#5 (P3)** — the audit's "no plugin source drift since the last `.so`
  commit" is **FALSE**: two commits after `f519aa2` changed
  `src/tools/plugins/tool_subagent.cpp` and `src/tools/subagent.{h,cpp}`,
  including a `runBackground` return-type change
  (`std::string` → `std::vector<ChildResult>`) **across the plugin ABI**.
  The AGENTS.md policy note therefore says "flags **OR** sources".
* **#6 (P3)** — the audit's "the loadtest catalog cache is one `git add .`
  away" is **FALSE**: the existing `*.db.*` rule already matches
  `scripts/loadtest/loadtest.db.models.json` (`git check-ignore -v`
  confirms). The explicit rule was still added for clarity.
* **#4, #7** — confirmed correct and fixed.

### The worker CPU number — corrected (100× error)

The earlier "the worker used 82 ms CPU" figure was a **unit bug** in
`/tmp/opencode/perf/thread_cpu.py`: `/proc/<tid>/stat` reports clock
ticks, and the conversion divided by 1000 instead of multiplying by
`1000.0 / CLK` (CLK = 100 ⇒ 1 tick = 10 ms). Corrected numbers for the
6-turn flood run: **worker 8.22 s** (5 270 user + 2 950 sys), **UI
2.80 s**, total 11.32 s. `cpu_probe` measures **wall-clock**, not CPU.

### The flood run's scope breakdown (worker-side, wall-clock)

From `nexus-agent-1796383003.log`: `session_log_append` 1 531 947 µs/139x
(SQLite, not JSON) · `compaction_gate_summarize` 1 412 951 µs/12x (an LLM
call) · **`req_serialize` 1 307 239 µs/66x** · **`sse_feed` 700 500
µs/6015x** · `surface_build` 227 461 µs/6x · `sse_fold` 133 543 µs/6015x ·
`delta_handoff` 94 528 µs/5454x · `req_build` 89 599 µs/66x ·
**`reply_parse` 84 592 µs/54x** · `PLB_total` 82 316 µs/5454x.

The two JSON-heavy scopes are **2.01 s of the worker's 8.22 s CPU (24 %)** —
the addressable budget for the RapidJSON migration (design §4).

## Verification notes

**#1 P1 — CONFIRMED by code reading (not just the audit's probe).**

The vendored fork's dispatch (`third_party/nexus-tui/nexus_tui.hpp`):

- `App::run` step 1.7 (`:17777`): registered keys — `Enter` is registered
  with `consume=false`, so the event continues;
- step 2 (`:17791`): the focused widget — `focused_widget_->on_event(event)`,
  and `if (consumed) continue;` skips the rest of the dispatch;
- the dialogs are dispatched last, inside the root dispatch.

`Widget::set_focus(true)` (`:3124`) sets the static `focused_widget_`
(`:3128`), and `Button::on_event` fires `on_click_()` on
`event.is_activate()` and **returns true** (consumed) — so the dialog's own
`on_event` never sees that Enter.

Our path: `onEnter` (`src/main.cpp:4857`) checks `g_activePicker` FIRST; on
the Enter that typed `/sessions` no picker is open yet, so it calls
`submitInput(false)` → the slash handler opens the picker →
`armGhostEnter()` (`src/main.cpp:4614`, `:4659`) + `select(0)` →
`rows[0]->set_focus(true)` → the static focus is now the row's Button.
Step 2 then fires that Button's `on_click_` → `wrapAction` →
`claimActivation()` succeeds (first claim) → **the first row is applied on
the ghost Enter**, and the event is consumed, so `PickerDialog::on_event`'s
ghost check (the only other consumer) never runs — the armed ghost is never
consumed.

The audit's conclusion is right: the ghost check sits in the two places that
never run first. The fix belongs where the action actually fires — the
shared wrapper.

**Design note (my addition, not in the audit).** The audit's recommended
wrapper ("if a ghost is armed → consume it and return; else if claimed →
return; else claim and run") is sound for our dispatch, because `routeEnter`
is *not* reached on the ghost Enter (the picker is not open when `onEnter`
starts, and `onEnter` returns right after `submitInput`). Verified above.
To keep that property from being accidental, the gate becomes ONE method
(`PickerActivation::allowAction()`) used by every path, and the audit's
"stop consuming the ghost anywhere else" rule is applied literally.

**#2 P1 — the test models a dispatch that cannot happen.** The current
`tests/test_picker_activation.cpp` simulates `routeEnter(...)` then
`rowActivate(...)` and asserts one activation across "both dispatch paths".
In the fork the Button consumes the event, so the dialog's `on_event` never
runs for it. The replacement test links the vendored header and drives the
REAL dispatch order, with the REAL `PickerActivation` gate in the loop.

## Out of scope (separate threads, still open)

- the 64-round tool-loop cap (evidence in
  `plans/reference-notes/per-core-async-harness.md`, "Loop-limit design note");
- the per-core reactor / mesh performance question (same doc).

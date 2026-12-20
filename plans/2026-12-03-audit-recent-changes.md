# Verification audit — the recent change series (2026-11-30 .. 2026-12-03)

**Date:** 2026-12-03
**Auditor:** nexus-agent (read-only audit — no source changes, no git mutation)
**Scope:** the twelve commits ahead of `origin/revendor-cpptui`, plus the
uncommitted working tree (the picker activation, the lane status segment, the
status rail/hint, and the rebuilt plugin binaries).
**Method:** source reading, comment-stripped code comparison between
revisions, build-flag inspection, an executable dispatch probe against the
vendored `third_party/nexus-tui/nexus_tui.hpp`, and the full ctest run.

Everything below is graded by severity. **P1** is a live functional defect,
**P2** is a gate or contract correctness problem, **P3** is hygiene and
documentation drift, **P4** is coverage and maintenance.

---

## 0. The state this audit found

| Tree | Branch | HEAD | Working tree |
|---|---|---|---|
| `/home/x1bncwn/claude/nexus-agent` | `revendor-cpptui` | `c7bbc36` | 24 tracked files modified, 9 untracked paths |

* 12 commits ahead of `origin/revendor-cpptui`; nothing pushed.
* Uncommitted **source**: `src/main.cpp`, `src/tui/lane_keys.h`,
  `src/tui/status_fit.h`, `tests/CMakeLists.txt`, `tests/test_status_fit.cpp`,
  plus the new `src/tui/lane_status.h`, `src/tui/picker_activation.h`,
  `tests/test_lane_status.cpp`, `tests/test_picker_activation.cpp`.
* Uncommitted **binaries**: all 19 tracked `tools/lib/libtool_*.so` (they
  match the current local `-O3` build; the tracked copies in `HEAD` predate
  it).
* Untracked **artifacts**: `build-o3/`, `build-prof/`, `docs/`, `gmon.out`,
  `plans/2026-11-19-verification-findings.md`, `scripts/loadtest/lane_nav_probe.sh`.

**Gate evidence collected during this audit**

* `ninja -C build -n` → `no work to do` (the current binary already contains
  the working tree's `src/main.cpp`).
* `ctest --test-dir build` → **69/69 passed**, 309 s (the `subagent` suite is
  261 s of that).
* A throwaway `Release`-configured tree (`/tmp/rel_probe`) was configured to
  inspect the flags a non-default build type produces (see P2-1).

---

## P1 — The ghost-Enter fix does not work: `/sessions` and `/theme` apply their FIRST ROW instantly

**What the change claims.** `src/tui/picker_activation.h` and the rewritten
`PickerDialog` in `src/main.cpp` arm a *ghost Enter* when a picker is opened
from inside the Enter-key handler, so the Enter that opened the picker cannot
also activate a row. The header states the rule: "the GHOST Enter — a picker
opened synchronously from inside the Enter-key handler (/theme, /sessions) has
the SAME Enter keypress still in flight; the arm drops exactly that one
Enter."

**Why it does not hold.** The vendored fork dispatches a key event in this
order (`App::run`, `nexus_tui.hpp` ≈ lines 17777–17800 and 18052–18069):

1. registered keys — `Enter` is registered with `consume=false`, so the event
   keeps going;
2. the **focused widget**'s `on_event`;
3. … dialogs are dispatched LAST, inside the root dispatch.

`PickerDialog::select(0)` calls `rows[0]->set_focus(true)`, which sets the
fork's static `focused_widget_` to the first row's **Button** — immediately,
inside the Enter handler. So when the *same* Enter continues to step 2, the
focused widget is that Button, and `Button::on_event` calls `on_click_()` on
`event.is_activate()` (line 5013) — the action fires on the ghost Enter. The
event is then **consumed**, so the dialog's own `on_event` (the only other
place that checked the ghost flag) never runs and the armed ghost is never
consumed.

The consequence: typing `/sessions` immediately switches to the first session
in the list and closes the picker; typing `/theme` immediately applies the
first theme in the registry. The pickers never wait for a deliberate Enter.

**Proof (an executable probe against the vendored fork).** The probe below
mirrors the real order (registered key → focused widget → dialog) with the
working tree's `PickerActivation` semantics. It is reproduced in the appendix;
the observed output is:

```
=== the Enter that types /sessions ===
   [step 1.7] onEnter -> submitInput -> the /sessions handler opens the picker
   [step 2] the focused widget is the BUTTON
      >>> THE ACTION FIRED (activations=1) -- the picker would switch to row 0 / apply the theme
   [step 2] consumed=1  activations=1
=== after the GHOST Enter: activations=1  ghost still armed=1
```

`ghost still armed=1` is the smoking gun: the armed ghost was never consumed,
because the path that actually fires the action is the Button's, not the
dialog's.

**Is it a regression or pre-existing?** Pre-existing — the old
`swallow_next_enter` flag was checked in exactly the two places that never
run first (`routeEnter` and the dialog's `on_event`), so `HEAD` has the same
instant-apply behavior. The working tree does **not** fix it; it only
documents that it intends to.

**The fix.** Put the ghost check where the action actually fires — inside the
shared wrapper — and stop consuming it anywhere else:

* `wrapAction` becomes: if a ghost is armed → consume it and return (drop the
  Enter entirely); else if the activation was already claimed → return; else
  claim and run the action;
* `routeEnter()` stops calling `consumeGhostEnter()` — it just runs
  `actions[selected]()` (the wrapper handles the ghost);
* `PickerDialog::on_event` drops its ghost check (the dialog's `on_event`
  only sees the Enter when the focused widget did not consume it, which is
  exactly the case the wrapper must handle).

With that shape the ghost event is dropped by the Button's wrapper, and the
deliberate Enter runs the action once through the app's registered key
(`routeEnter`), with the one-shot claim refusing the Button's second attempt.

**Note on the one-shot claim.** The claim itself is a genuine improvement and
should be kept: without it the `/models` picker (opened by the
`ModelsFetched` event, not by an Enter) fires its pick **twice** — once from
`routeEnter` and once from the Button's activate path — which `HEAD` does.

---

## P1 — The unit test that "covers" P1 pins a dispatch order the fork does not have

`tests/test_picker_activation.cpp` simulates the dispatch with two local
helpers: `routeEnter(...)` then `rowActivate(...)`. It asserts that the
deliberate Enter fires the action exactly once across "both dispatch paths".

But in the fork the two paths cannot both see the same Enter — the Button's
`on_event` **consumes** the event, so the dialog's `on_event` never runs for
it. The test therefore models a dispatch that does not exist, which is why it
went green while the defect stayed live.

**Recommendation.** Re-pin the oracle against the real order: the Button's
activate path fires FIRST (and consumes the event), the app's registered key
fires on the *next* Enter. The pure state machine can still be tested, but
the *ordering* assertion must mirror `nexus_tui.hpp`'s dispatch, and the
end-to-end shape is best pinned by a small probe (the appendix) that links
the vendored header — it needs no terminal.

---

## P2 — An explicit `Release`/`RelWithDebInfo` build silently voids the assert-based tests

Commit `4ec8ce5` states: "NDEBUG is applied to the RUNTIME targets only: the
unit tests are plain assert() mains, so they must keep their assertions even
when optimized."

That holds only for the **no-build-type default** (the `NEXUS_RUNTIME_NDEBUG`
path). With an explicit build type, CMake's own per-config flags carry
`-DNDEBUG` to **every** target, the tests included. Verified by configuring a
throwaway tree with `-DCMAKE_BUILD_TYPE=Release` and reading the generated
flags:

```
tests/CMakeFiles/test_job_registry.dir/test_job_registry.cpp.o
   FLAGS  : -O3 -DNDEBUG -std=gnu++17
   DEFINES: -DHAVE_VALIJSON -DNEXUS_SOURCE_DIR="…"
```

`test_stall_clock` — twelve `assert()` calls and nothing else — compiles to a
no-op that passes unconditionally under that configuration (confirmed: it
builds, runs, and exits 0).

**Blast radius.** The suite has 2,156 `CHECK()` assertions (self-reporting,
NDEBUG-immune) and **346 `assert()`** assertions across nine files. Eight of
those files use `assert()` as their **only** mechanism:

* `test_child_lane_text.cpp`, `test_clickable_paragraph.cpp`,
  `test_cpu_probe.cpp`, `test_job_registry.cpp`, `test_lane_nav.cpp`,
  `test_skill_manager.cpp`, `test_stall_clock.cpp`, `test_web_policy.cpp`.

A Release-configured gate is therefore a **false green** for the job
registry, the web policy, the lane navigation, the clickable paragraph, the
skill manager, the CPU probe, the stall clock and the child-lane text.

**Fix (either is sufficient; the first is better).**

1. Convert the eight assert-only files to the `CHECK()` macro the other sixty
   files already use — the suite then has one failure-reporting idiom and no
   NDEBUG sensitivity at all;
2. or strip `-DNDEBUG` from the test targets explicitly (for example
   `-UNDEBUG` in the test target's compile options), so any configuration
   keeps the assertions alive.

Either way the comment in `CMakeLists.txt` should say what is true: the
default (no build type) keeps the tests' assertions; an explicit Release
configuration does not, unless the tests defend themselves.

---

## P2 — `AGENTS.md` describes the appdata watchdog wrongly, and the code follows the *other* rule

`AGENTS.md` (the streaming-transport-hardening bullet) says the deadline clock
"touches it ONLY on visible deltas (content/reasoning/tool — keepalive noise
doesn't reset)". `src/core/stall_clock.h` repeats it: "the appdata watchdog
counts visible deltas".

The code does the opposite, deliberately and correctly: `SseWriteCallback`
touches the clock on **any** byte off the wire, including keepalives
(`src/core/llama_client.cpp` line 67, before the adapter feed), and
`foldSseEvent` (`src/core/sse_state.h`) does not touch it at all. The
surrounding comments give the reason — minute-scale zero-byte reasoning
TTFB on NIM, and the 08:20 kimi-k3 stall where keepalives defeated the
byte-counting guard.

The behavior is right; the **contract document** is wrong. An agent that
"fixes" the code to match `AGENTS.md` would reintroduce the rotation carousel
that killed live generations.

**Fix.** Update the `AGENTS.md` bullet and the `stall_clock.h` header to the
implemented rule: the clock is touched on any byte off the wire; visible
deltas are not what resets it.

---

## P3 — The tracked plugin binaries are stale relative to the new `-O3` default

The plugin `.so` files are tracked in git on purpose (the repo-root run needs
them without a build step) and the CMake POST_BUILD step copies them into the
source tree. The consequence is that every flag change silently invalidates
19 tracked binaries:

* the 19 worktree copies differ from the 19 tracked copies in `HEAD`;
* the worktree copies match `build/tools/lib` exactly (they are the current
  `-O3` build);
* `build-prof/` and `build-o3/` contain **no** plugin binaries at all — their
  `tools/lib` directories are empty, so those two trees were configured but
  never built the plugins;
* a source audit shows **no** plugin source drift since the last `.so` commit,
  so the difference is flag-driven, not semantic — the tracked copies are
  merely built with the old (unoptimized) flags.

**Fix / recommendation.** Decide the policy explicitly and write it down:

* if the tracked binaries stay, rebuild and commit them whenever the flags
  change (the working tree already carries that rebuild — the 19 modified
  files), and add a note in `AGENTS.md` next to the plugin-ABI bullet that
  the tracked binaries are build artifacts of the current flag set;
* better: stop tracking them and have the run path resolve the plugins from
  the build tree, or add a `make`-style target that refreshes them before a
  run. The current design means a plain `git pull` can hand the operator
  binaries that do not match the source they just pulled.

---

## P3 — `.gitignore` misses the artifacts this tree now produces

The current `.gitignore` covers `build/`, `build-asan/`, `build-fix/`,
`config.local.json`, `config.json`, the logs, `*.db*`, `session-*.md` and
`tests/Testing/`. It does **not** cover:

* `build-o3/`, `build-prof/` — the profiling/optimization trees (both present
  and untracked right now);
* `gmon.out` — the gprof output (954 KB, present and untracked);
* `docs/` — an untracked analysis document (27 KB);
* the **loadtest** catalog cache: the root-level rule only ignores
  `nexus-agent.db.models.json`, but the loadtest rig writes
  `scripts/loadtest/loadtest.db.models.json` (untracked today — one `git add
  .` away from being committed).

**Fix.** Add `build-*/`, `gmon.out`, and `scripts/loadtest/*.models.json` to
`.gitignore`; decide explicitly whether `docs/` is a wanted directory (then
track it) or scratch (then ignore it).

---

## P3 — `AGENTS.md` carries stale facts

* "tests/ **29** unit-test binaries (pure logic only; **30** CTest entries)" —
  the tree now has **68** test binaries and **69** CTest entries (the CPU
  probe suite runs twice, off and on). The count has been wrong for a long
  time; it is exactly the kind of number that stops being checked once it is
  wrong.
* "API keys are sensitive in logs/UI: `listApiKeys()`/`listProviders()` return
  full values and callers must mask before display." Both functions were
  **deleted** in `162774c` (the zero-caller API deletion) — zero references
  remain in `src/` or `tests/`. The rule is harmless but points at an API
  that no longer exists.

**Fix.** Refresh both lines.

---

## P3 — The working tree's UI changes have no live-battery evidence, and the rail width is not pinned

The uncommitted UI changes are:

* the status row's left rail 2 cells → 1 cell (operator ruling 2026-12-02);
* both hint forms gain exactly one trailing space (`" ctrl+p commands "`,
  `" ctrl+p "`) — `src/tui/status_fit.h`, pinned by
  `tests/test_status_fit.cpp`;
* the lane segment now counts **every** lane (live + settled), so the
  "↓ N subagents" affordance survives the children settling
  (`src/tui/lane_status.h`, pinned by `tests/test_lane_status.cpp`).

The two **pure** decisions are unit-pinned and the four new/changed tests pass
(`status_fit`, `lane_status`, `picker_activation`, `wrap_spans` — 4/4).
The **visual** results are not:

* the rail width lives in `src/main.cpp` only — no test asserts the status
  row's left inset, so a future edit can silently move the spinner again;
* `AGENTS.md`'s "live-test before commit" rule applies to any change touching
  `src/main.cpp`. The tree contains a new probe
  (`scripts/loadtest/lane_nav_probe.sh`, untracked) that *prints* panes and
  asserts nothing, and no captured evidence of the rail/hint/lane-segment
  rendering in the current state.

**Fix.** Run the live battery (fake SSE server under `tmux`) and capture the
status row for: no lanes, one running lane, one settled lane, a focused lane,
and the narrow-bar (degraded hint) case. If the rail inset is to be protected,
extract it into the pure fitting layer (`src/tui/status_fit.h`) so a unit can
pin it.

---

## P4 — `Paragraph::line_count()` — the new shared measurement path — has no unit pin

Commit `109dde0` did two things: made the incremental wrap permanent, and
moved the app's two height-measurement paths (`fitParagraph` in `src/main.cpp`
and `MbPart::measureWidget` in `src/tui/mb_part.h`) onto the paragraph's own
`line_count()` instead of their own full `wrap_text_static`.

The incremental **layout** is well pinned: `tests/test_wrap_spans.cpp` case 8
compares the incremental paint against a fresh paragraph's paint over the
app's real growth pattern, and pins the shrink fallback. That is the right
oracle.

The incremental **count** is not pinned at all: no test in the tree calls
`line_count()`. It is a separate cache with a separate incremental path
(`count_lines_ - old_lines + new_lines`), and a wrong count silently pins a
paragraph's height — a clipped transcript tail or a gappy row — with no test
failure.

**Fix.** Add a case to `tests/test_wrap_spans.cpp` (or `test_mb_part.cpp`):
assert that `line_count()` equals the number of lines the paragraph actually
paints, for: plain text, styled text, an append-only growth (the incremental
count path), a shrink, and a width change.

**Also (minor).** The commit message says "share line_count with measurement",
which reads as "one shared layout". The header at `nexus_tui.hpp` ≈ line 3984
explains why there are deliberately **two** caches (the render layout and the
measurement count) — sharing one thrashed it and cost 61% → 80% render CPU.
The message could say "one wrap algorithm, two caches".

---

## P4 — The lane count and the lane order are coupled only implicitly

`src/tui/lane_status.h` counts `running + settled` for the affordance, and
`src/tui/lane_nav.h`'s `laneCycleOrder` sorts **live first, settled after**.
The affordance's number therefore matches the picker's total, but nothing
pins that relationship: if the picker's order ever changes (for example to
settled-first), the affordance would still be right but the ordering would
not be — and no test crosses the two headers.

**Fix (small).** One test that builds a mixed lane set, asks `laneStatus` for
the count and `laneCycleOrder` for the order, and asserts the count equals
the order's size.

---

# What I checked and found CLEAN

These are positive results — they are the reason the series can be trusted in
the areas they cover.

**The `llama_client` trim series (`162774c` … `a63ddd6`) introduced no
behavior regressions.** I compared the code with comments and whitespace
stripped, revision by revision:

* `162774c` (delete the zero-caller API and the unobserved rate limiter) —
  the only code deltas are the deletions themselves: the rate limiter's
  bookkeeping hooks, and twenty public methods with **zero** remaining
  references in `src/` and `tests/` (I checked each name). The 429 /
  `Retry-After` handling is owned by `ApiKeyRotator` and `http_retry`, both
  still live.
* `8a1d184` (comment-only retirement) — **code identical**.
* `d48965b` (the narration for the trim) — **code identical**.
* `a63ddd6` (the `stepInflight` split) — the diff is mechanical: the four
  declared edits (`isValidEnvelope` lifted to a file-scope helper,
  `drainSteers` taking `req` explicitly, one comment moved to its site, one
  indentation fix) plus the extraction itself. The phase transitions and the
  return statements are unchanged.

**The `-fno-plt` scoping in `4ec8ce5` is correct.** The flag is applied to
the `nexus-agent` executable only; the plugins keep lazy PLT binding, which
is what the MCP serve host needs (it deliberately leaves the actor-coupled
setters unset). Verified in the generated flags: the executable's object
carries `-O3 -fno-plt`, the test objects do not.

**The incremental wrap's correctness oracle is real.** The layout-equality
case compares the incremental paint to a fresh paragraph's paint over the
app's actual growth pattern (whole styled paragraphs), and the shrink case
pins the fallback. The optimization is sound; only the measurement twin is
unpinned (P4).

**The natural lane order is a strict weak ordering.** `naturalLess` compares
digit runs numerically and strips leading zeros; the shorter-run-is-the-prefix
rule keeps it transitive, so `std::stable_sort`'s contract holds. The
`laneCycleOrder` tests cover the mixed live/settled case.

**The one-shot activation claim fixes a real double-fire** on the `/models`
picker, which in `HEAD` runs its pick twice (the registered key and the
focused row's activate path).

---

# Recommendations, in order

| # | Action | Severity | Effort |
|---|---|---|---|
| 1 | Move the ghost-Enter check into the shared action wrapper; drop it from `routeEnter` and the dialog's `on_event` | P1 | small |
| 2 | Re-pin `tests/test_picker_activation.cpp` against the fork's real dispatch order (Button first, then the registered key on the next Enter); keep a probe that links the vendored header | P1 | small |
| 3 | Convert the eight assert-only test files to the `CHECK()` macro (or strip `-DNDEBUG` from the test targets) | P2 | small |
| 4 | Correct the `AGENTS.md` appdata-watchdog sentence and the `stall_clock.h` header to the implemented rule (any byte touches the clock) | P2 | minutes |
| 5 | Decide the plugin-binary policy; rebuild and commit them if they stay tracked; add the policy note to `AGENTS.md` | P3 | small |
| 6 | Extend `.gitignore`: `build-*/`, `gmon.out`, `scripts/loadtest/*.models.json`; decide on `docs/` | P3 | minutes |
| 7 | Refresh the `AGENTS.md` test count (68 binaries / 69 CTest entries) and drop the `listApiKeys()`/`listProviders()` sentence | P3 | minutes |
| 8 | Run the live battery for the status rail / hint / lane-segment changes and capture the panes; consider moving the rail inset into the pure fitting layer so it can be pinned | P3 | medium |
| 9 | Add a `Paragraph::line_count()` unit pin (paint-equality, append growth, shrink, width change) | P4 | small |
| 10 | Add one test crossing `laneStatus`'s count with `laneCycleOrder`'s order | P4 | minutes |

**Not recommended without an operator decision:** any git mutation (no
commit, no push) — the tree stays as it is until the operator says so.

---

# Appendix — the dispatch probe (reproducible)

The probe links the vendored header and mirrors the fork's key dispatch:
registered keys (`consume=false`) → the focused widget's `on_event` → the
dialog's `on_event`. It models the working tree's `PickerActivation`
semantics (ghost arm/consume + the one-shot claim) and the real
`PickerDialog::select(0)` behavior (the first row's Button takes the focus).

```cpp
// /tmp/faithful_probe.cpp — compile:
//   g++ -std=gnu++17 -I third_party/nexus-tui /tmp/faithful_probe.cpp -o /tmp/faithful_probe
#include <nexus_tui.hpp>
#include <cstdio>
using namespace nexustui;

class FocusPeek : public Widget {           // peek at the protected static
 public:
  static Widget* current() { return focused_widget_; }
  void render(Buffer&) override {}
};

class ProbeDialog : public Dialog {         // the working tree's semantics
 public:
  explicit ProbeDialog(App* app) : Dialog(app, BorderStyle::Rounded) {}
  void armGhostEnter() { ghost_armed_ = true; }
  bool consumeGhostEnter() {
    if (!ghost_armed_) return false;
    ghost_armed_ = false;
    return true;
  }
  bool claimActivation() {
    if (activated_) return false;
    activated_ = true;
    return true;
  }
  std::function<void()> wrapAction(std::function<void()> action) {
    auto state = this;
    return [state, action]() {
      if (!state->claimActivation()) return;
      if (action) action();
    };
  }
  void addRow(const std::shared_ptr<Button>& b) { rows.push_back(b); add(b); }
  void select(int i) {
    selected = std::max(0, std::min(i, (int)rows.size() - 1));
    for (size_t k = 0; k < rows.size(); ++k)
      rows[k]->set_focus((int)k == selected);
  }
  bool on_event(const Event& e) override {
    if (!is_open) return false;
    if (e.is_key_event()) {
      if (e.is_enter() && consumeGhostEnter()) return true;
      if (e.is_enter()) return true;
    }
    return Dialog::on_event(e);
  }
  std::vector<std::shared_ptr<Button>> rows;
  bool ghost_armed_ = false;
  bool activated_ = false;
  int selected = 0;
};

int main() {
  App app;
  auto dlg = std::make_shared<ProbeDialog>(&app);
  auto btn = std::make_shared<Button>("row 0 (the FIRST session)");
  dlg->addRow(btn);
  int activations = 0;
  btn->set_on_click(dlg->wrapAction([&] { ++activations; }));

  app.register_key(13, [&] {          // the app's onEnter -> submitInput
    dlg->armGhostEnter();             //   -> the /sessions handler
    dlg->open();
    dlg->select(0);                   //   -> the Button takes the focus
  }, false, false, false, /*consume=*/false);

  Event enter; enter.type = EventType::Key; enter.key = 13;

  App::KeyBinding kv = {enter.key, enter.ctrl, enter.alt, enter.shift};
  app.key_events_.find(kv)->second.callback();      // step 1.7
  Widget* f = FocusPeek::current();                  // step 2
  if (f) f->on_event(enter);
  std::printf("after the GHOST Enter: activations=%d  ghost still armed=%d\n",
              activations, (int)dlg->ghost_armed_);
  return 0;
}
```

Observed: `activations=1`, `ghost still armed=1` — the action fired on the
ghost Enter, and the armed ghost was never consumed.

The same probe with the wrapper changed to consume the ghost first (the
recommended fix) reports `activations=0`, `ghost still armed=0` for the ghost
event, and `activations=1` for the operator's next Enter.

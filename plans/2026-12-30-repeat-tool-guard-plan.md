# The repeat tool guard — 2026-12-30

Mining item 1 (plans/2026-12-30-reference-notes-mining.md) — the port of
dsh's `packages/guard/repeat-tool-reminder` (kimi's `toolDedupe` converges on
the same class). The failure it kills: the model repeating the same call with
identical arguments in a stuck loop — tokens burned, no progress, and (in the
nudge-budget era) turn aborts.

## The source design (studied from the dsh source, src/index.ts)

- **Advisory, never a veto** — the guard enriches the result; it never blocks,
  delays, or rewrites a call.
- **The chain** — one identity per agent: `(tool name, canonical args)` with a
  consecutive count. A different tracked call REPLACES the chain (count 1).
- **Canonical args** — deep key-sort + compact stringify; property order is
  ignored. The chain key always compares the FULL canonical string.
- **Thresholds [3, 5, 8]** — reminders fire at EXACT consecutive counts, never
  between them and never past the last. The first threshold is the gentle
  tier; the later ones are detailed (tool, run length, args preview capped at
  500 chars with an omitted-count marker).
- **Excluded tools are TRANSPARENT** — neither counted nor reset; bookkeeping
  calls interleaved into a loop cannot launder it.
- **Restart-set tools** — a SUCCESSFUL call ends the chain without counting;
  a failed call counts like any other (hammering a failing wait still draws
  reminders).
- **Reset on user interjection** — repetition across a new user message is not
  a loop.
- **Count point: post-execute** — denied/failed calls flow through the same
  count (a model hammering a denied call is exactly the loop worth breaking).

## The port decisions

- **Seam**: `src/core/repeat_guard.h` — header-only, pure:
  `canonicalArgsJson` (deep key-sort; scalars via the project's
  `serializeJson`; object keys via a Writer-escaped string form),
  `RepeatGuard` (one chain: name + canonical args + count),
  `repeatGuardReminder` (the two templates — the first threshold gentle, the
  later detailed with the bounded preview), the constants
  (`kRepeatGuardThresholds = {3, 5, 8}`, `kRepeatGuardArgsPreviewChars = 500`),
  the sets (`repeatGuardExcluded`: todo, think; `repeatGuardRestarts`:
  job_output, ask_user, subagent_status — our waits/observers).
- **State**: a `RepeatGuard` member on `InflightRequest` — per-turn by
  construction (a new prompt = a new request = a fresh chain; the move ctor is
  `= default` and the guard is trivially movable). Children get their own
  (no chain sharing — the dsh contract).
- **Wiring**: `runOneCall` (llama_client.cpp) — count POST-execution; the
  success flag is the existing `Error`-prefix discriminator; the reminder is
  appended to `tool_result` IN-BAND before the toolSink end event (the UI row,
  the typed log, and the model's context all carry it honestly). Unknown-tool
  refusals count like any other call (the dsh denied-call rule).
- **Steer reset**: `drainSteers` — an operator steer (user-role group) resets
  the chain; a settle notice (developer-role) does NOT (the environment
  speaking is not an interjection).
- **Preview bound**: the head-truncation cuts at a UTF-8 boundary (a
  mid-sequence cut would ship invalid UTF-8 into the next request).
- **No config knobs** — the dsh defaults are the constants; a knob can come if
  the operator wants one (the compaction-nudge precedent hardcodes its retry).

## The pins

`tests/test_repeat_guard.cpp` (pure suite, no string matching — counts,
canonical-form equality, empty/non-empty reminder presence):
- canonicalization: key-order independence (flat + nested), array order
  MATTERS, null/empty args deterministic.
- chain: counts 1-2 silent, 3 fires, 4-6 (5 fires), 7 silent, 8 fires, 9+
  silent (exact-count semantics).
- reset: a different call replaces the chain; `reset()` starts fresh.
- excludes: an excluded tool between repeats neither resets nor fires; an
  excluded tool NEVER fires (however many repeats).
- restarts: a successful restart-set call ends the chain; a FAILED
  restart-set call counts like any other (fires at 3).
- preview bound: a 10K-char canonical args → the detailed reminder stays
  bounded (arithmetic); a UTF-8 straddling the cut → the reminder stays valid
  UTF-8 (structural walk).

**Known gap (documented, not shipped)**: no engine-level pin this iteration —
the engine rig lives in `test_tool_loop_cap.cpp` (~400 lines of harness); a
second binary would duplicate it and extending that binary misnames it. The
path when needed: add a case there (script three identical `probe` calls via
the virtual tool; the oracle = the typed log's tool/result content sizes —
content3 > content1 == content2) or extract the rig into a shared test header.

## The sites

- `src/core/repeat_guard.h` (new).
- `src/core/llama_client.h` — the `RepeatGuard` member + the include.
- `src/core/llama_client.cpp` — the runOneCall observe/append + the
  drainSteers reset.
- `tests/test_repeat_guard.cpp` (new) + `tests/CMakeLists.txt`.
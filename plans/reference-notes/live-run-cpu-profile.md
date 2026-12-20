# The live-run CPU profile (where the 13% went)

**Status:** measured 2026-12-13 against the operator's live audit run
(session `s-20261213-162631`, PID 19595, `NEXUS_CPU_PROBE=1`). Numbers
below are from the per-run log `nexus-agent-1797197191.log` (~40 min) and
`/proc/<pid>/task/*/stat`.

## The shape of the load

Per-thread CPU over a 5 s window (ticks = 10 ms):

| thread | role | user | system | total |
|--------|------|------|--------|-------|
| 19595 | UI / loop | +27 | +7 | **6.8%** |
| 19597 | agent worker | +11 | +17 | **5.6%** |
| 19598 | idle (futex) | 0 | 0 | 0% |

Cumulative: the worker has spent 313 s of SYSTEM time against 184 s of
user time (the SQLite event writes and the socket I/O); the UI thread is
294 s user against 63 s system (the rendering).

## The probe census (aggregated over the whole run)

Per-call cost × call count, sorted by total time. `tool_exec` and
`compaction_gate_summarize` are BLOCKING waits (the summarizer call took
114 s), not CPU:

| scope | total | calls | µs/call |
|-------|-------|-------|---------|
| lane_think_render | 50.8 s | 273 141 | 186 |
| sse_fold | 47.0 s | 299 938 | 157 |
| delta_handoff | 44.7 s | 305 036 | 147 |
| contentHeight | 36.4 s | 304 283 | 120 |
| styledWindowRows | 30.5 s | 304 283 | 100 |
| formatAll_layout | 23.5 s | 304 283 | 77 |
| session_log_append | 22.7 s | 3 287 | 6 893 |
| swr_walk | 18.4 s | 304 283 | 60 |
| log_append_insert | 13.1 s | 3 343 | 3 923 |

## The finding

**The stream rate IS the frame rate.** The child lane's reasoning stream
delivers ~125 deltas/s (`sse_fold` 299 938 calls over ~40 min). Every
delta posts a paint callback, and every posted callback makes
`nexustui::App::run` render a frame — so the app renders ~127 frames/s
(`contentHeight` / `styledWindowRows` / `formatAll_layout` / `swr_walk`
all ran 304 283 times, once per delta).

Per delta the UI pays ≈ 385 µs of transcript layout + window read and
≈ 186 µs of lane paint; the worker pays ≈ 304 µs of SSE fold + delta
handoff. 125 deltas/s × ≈ 875 µs ≈ **11% CPU** — which is the reported
15.8% average with the rest.

The paint WORK is already coalesced (`PLB_total` ran 28 105 times, ≈ 12/s
— the feed's dirty flag), but the FRAME (the layout + the window read over
every part) is not: it runs per post, and a post happens per delta.

**The lane's own render is the second half.** `lane_think_render` ran
273 141 times at 186 µs — the lane's live body is the FULL accumulated
reasoning (`nexus::laneLiveBody` is a pass-through; the bounded window
that used to bound it was removed by the 2026-11-14 parity fix). The
markdown amortization keeps the CLOSED blocks O(1) per close, but the
frame around them is not amortized.

## What this points at (for the fix workstream)

1. **Coalesce the delta→frame path.** The terminal cannot show 127
   frames/s; the app should render at the display's cadence, not at the
   model's delta rate. One pending-paint flag (the post paints the latest
   snapshot) instead of one frame per delta is the single biggest lever
   (≈ 385 µs × 125/s ≈ 5% CPU).
2. **The lane's live body** must not re-pay the whole body per delta.
3. `session_log_append` (6.9 ms/call) and `log_append_insert` (3.9 ms/call)
   are the SQLite event writes: WAL + busy_timeout with FOUR writers (the
   parent + three children) on a 148 MB database. The cost is fsync
   serialization, not CPU — it shows up as the worker's system time.

## The reusable method

The per-run probe census (`CPU_PROBE` lines) aggregated by scope, plus the
per-thread `/proc/<pid>/task/*/stat` deltas, separates "the stream rate
became the frame rate" from "one operation is intrinsically slow". The
first is a scheduling defect; the second is an algorithmic one. They need
different fixes, and the census says which is which.

## 2026-12-15: the drain was built, measured, and REMOVED

**Status:** the CPU defect is **NOT fixed**. The operator's directive
(2026-12-15): the event-drain coalescing was not authorized and was taken
out ✓ (`src/tui/event_drain.h`, its test and its wiring are gone ✓; the
sink is back to one posted callback per event ✓).

**What the fake-server rig proved, and what it did not.** The rig
(`scripts/loadtest/fake_sse_server.py` in `thinklong` mode under tmux, an
isolated `db_path`, `NEXUS_CPU_PROBE=1`) is NOT a real-world condition:
the stream is a synthetic 30 ms-paced chunk feed into the MAIN lane, with
no provider latency, no tool rounds and no child lanes. Its CPU numbers
are a shape probe, not a verdict on the operator's runs ✓.

What it DID establish, with the operator's own probe:

- the census's shape is readable ✓ (`NEXUS_CPU_PROBE=1` → the per-run
  log's `CPU_PROBE` lines → the per-scope totals and call counts ✓);
- the MAIN lane's live reasoning body is a **single part** (`parts=7..9`
  for a 900-paragraph stream ✓) whose content is re-`set_styled` at every
  block close (`src/main.cpp` → `live.reasonSpansCache` → `thinkingPara`)
  ✓ — so the per-close work is O(body), and the stream's per-close total
  is O(n²) ✓;
- the frame rate still followed the delta rate in that rig
  (`frames/deltas = 1.014` ✓) — the drain coalesced nothing there,
  because the UI kept up with the deltas ✓.

**That mechanism is PRE-EXISTING, not a regression:** the same
closed-body structure (`reasonSpansCache` → one `set_styled` per close)
is in the pre-migration `HEAD` of `src/main.cpp` ✓ (`git show
HEAD:src/main.cpp` ✓). The 2026-10-15 mbuf plan's paragraph-granular
segmentation ("closed segment → its OWN part") was never applied to the
live reasoning body ✓ — the body is still two paragraphs (the closed
blocks + the active tail ✓).

**The operator's rule for any future candidate (2026-12-15):** a
performance change must be **env-gated** ✓, measured ✓, and **removed if
it does not yield** ✓. A candidate that cannot be turned off at runtime
and measured against the same run is not a candidate — it is a change.

**The live body is the only thing that should be per delta.** The closed
blocks are immutable once closed ✓; the per-delta work must be the active
tail only ✓. Any fix that re-wraps or re-copies the closed body per
delta is the wrong shape ✓ — the per-block-parts split (the 2026-10-15
plan's step 3) is the shape that matches the rule ✓, and it is NOT
implemented ✓ (it needs the operator's authorization ✓).

# The steer-at-turn-close re-arm stall (2026-12-10)

**Status:** CONFIRMED (live, deterministic unit test) → FIXED.
**Where:** `src/core/llama_client.cpp` — the single blocking wait in
`processAsyncBatch` (the "6. THE single blocking wait" block).
**Test:** `tests/test_steer_rearm.cpp` (ctest name `steer_rearm`).

## The symptom

A turn that ends with an unconsumed steer never finishes:

- the UI stays **busy** (the spinner never stops),
- the operator's next prompt sits in the queue forever
  (`queued (1) — Ctrl+S steers it into this turn`),
- the provider sees **no further request** — the agent is parked, not
  thinking.

The live rig caught it: the app was busy with one queued prompt and the
fake server logged no request for the rest of the run.

## The root cause

A steer (the operator's Ctrl+S, or a background child's settle notice)
that arrives while the **final** request is in flight is drained at the
turn close:

```cpp
// stepParsingReply — the clean final reply
if (steerPending() > 0) {
  ...echo the just-finished reply...
  const int n = drainSteers(req, req.messages, ...);
  if (n > 0) {
    req.phase = InflightPhase::BuildingBody;   // ← the RE-ARM
    return false;                               // ← "kick me again"
  }
}
req.phase = InflightPhase::Done;
```

The re-arm is correct — but the **wake source** was missing:

1. `stepBuildingBody` ends with `req.phase = InflightHTTP; return true;`
   and the comment says `// caller adds to multi`. So a request parked at
   `BuildingBody` has **NO curl handle in the multi**.
2. The completion-pull does not re-add it either (`reAdd == false` on
   that path) — the request stays in `inflight_` at `BuildingBody`.
3. The only thing that re-kicks a `BuildingBody` request is **block 3 of
   `pumpCore`** (the "Kick off any requests still at BuildingBody" loop),
   which runs at the top of the *next* `pumpCore` call.
4. The wait between two `pumpCore` calls wakes on: the mailbox eventfd,
   the curl sockets, the live job/subagent pipes, and real deadlines. A
   parked `BuildingBody` request contributes **none of them** — and
   `waitMs` defaults to the **1-hour safety net** (`3600000`).

⇒ The agent parked for up to an hour. The turn never closed, the busy
edge never fired, and the queue never drained.

The same shape exists at three other re-arm sites (they all set
`phase = BuildingBody` and return): the operator-cancel drain
(`[async-cancel]`), the context-overflow salvage, and the abort path.

## The fix

The wait's budget is capped to **0** when a request is parked at
`BuildingBody` — i.e. when a re-kick is pending:

```cpp
for (const auto& r : inflight) {
  if (r.phase == InflightPhase::BuildingBody) {
    waitMs = 0;
    break;
  }
}
```

The next `pumpCore` kicks it (block 3) and the request goes straight back
on the wire. No spin: `stepBuildingBody` either transitions to
`InflightHTTP` (the handle is added → the next wait is a real wait) or
fails into `Done` (the request is emitted and erased).

## The proof

**Unit (deterministic):** `tests/test_steer_rearm.cpp` drives the real
async dispatch loop against a local fake server that **delays its first
reply by 600 ms**; the steer is queued while that reply is in flight (so
the drain happens at the **close**, not at the request's build boundary).
The test asserts:

- the server sees a **second** request (the re-arm happened),
- the **busy edge closes** (the turn ended — the user-visible symptom),
- the reply sink fires (the answer after the steer).

Without the fix: 1 request, `busy edges=1`, no reply → 3 failures.

**Live (the tmux rig):** the `substatus` rig (a copy of
`scripts/loadtest/fake_sse_server.py`) with the parent's replies delayed
1 s and the child's 1.5 s, so the child's settle notice lands inside the
parent's final request:

| | requests seen by the fake server | the queued prompt |
|---|---|---|
| without the fix | **5** | stuck: `queued (1)`, spinner on |
| with the fix | **7** | dispatched and answered |

## The portable lesson

**A re-arm needs a wake source.** Any state-machine transition that parks
a request *outside* the curl multi must contribute a wake to the single
blocking wait — otherwise the loop sleeps through the transition. The
rule the codebase already follows for the *other* half of this problem is
the appdata watchdog ("the deadline folds into the single curl_multi_wait");
the re-arm was the missing member of that family.

Corollary for future work: when a new "kick me again" path is added to
the dispatch loop, it must either (a) keep a handle in the multi, or (b)
cap the wait. The `waitMs = 0` guard above makes (b) the default for
every current and future re-arm site — a new one cannot reintroduce the
stall without also defeating the guard.

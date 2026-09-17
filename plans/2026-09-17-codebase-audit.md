# Codebase Audit — 2026-09-17

Sweep of the current tree (HEAD 129b5ce + working state) for obvious errors.
Findings ranked by severity. Line numbers verified against the current files.

## CRITICAL

### A1. Live API keys committed to git (`config.json:15,21,26,31`)

Four live NVIDIA `nvapi-…` keys sit in the tracked `config.json` (plus a
pool of 4 more under `api_key_pool`). AGENTS.md is explicit: keys belong
ONLY in the gitignored overlay (`config.local.json`); the committed file
must stay key-free. Every commit since the initial one has carried them.

**Fix:** rotate all keys at NVIDIA, move them to `config.local.json`,
replace the values in `config.json` with `"nvapi-YOUR_KEY_HERE"` placeholders,
and commit the scrub. Rotation is mandatory — the committed history has
leaked them permanently.

## HIGH

### A2. SSL certificate verification disabled at 5 sites (`llama_client.cpp`)

`CURLOPT_SSL_VERIFYPEER`/`CURLOPT_SSL_VERIFYHOST` are set to `0L` at
lines 909–910 (async attempt), 1066–1067, 1322–1323, 1625–1626, and
2450–2451 (`doRawGenerate`). Every LLM request — including ones carrying
the API keys — is wide open to man-in-the-middle interception.

**Fix:** remove the overrides (curl verifies by default), or gate behind an
explicit `inference.insecure_skip_tls_verify` config knob that defaults
to false and logs a loud warning when enabled.

### A3. Shutdown deadlock while `ask_user` is pending (`agent.cpp`)

The ask handler parks the worker on `fut.get()` (agent.cpp:104).
`Agent::stop()` (agent.cpp:216–225) joins the inference thread but never
resolves a pending promise — `answerAsk` is only reachable from the UI's
Enter path. If the operator quits (or the app tears down) while a question
is pending, `inferenceThread_.join()` blocks forever: the worker is inside
a tool call inside `processAsyncBatch`, which never returns.

**Fix:** in `Agent::stop()`, before joining, resolve any pending ask:
`std::lock_guard lk(askMutex_); if (pendingAsk_) { pendingAsk_->set_value("");
pendingAsk_ = nullptr; askPending_ = false; }` — mirroring the supersede
path already in the handler.

## MEDIUM

### A4. ContextManager failure is silent (`context_manager.cpp:12–19`)

If `sqlite3_open` fails, the ctor prints to stderr, nulls `db_`, and every
subsequent method silently no-ops (`addMessage` returns without writing).
A full disk, bad path, or locked DB means the conversation is silently
NOT persisted — no error surfaces to the UI or the model.

**Fix:** expose an `ok()`/`healthy()` accessor; have `Agent` emit an
`AgentEvent::Error` at construction when persistence is down, and log at
ERROR (not just stderr) on write failures.

### A5. `/quit` typed while `ask_user` pending answers the question instead (`main.cpp:1423–1426`)

The Enter handler checks `pendingAsk` BEFORE command dispatch, so any
typed text — including `/quit` — is routed to `answerAsk`. The operator
cannot quit cleanly mid-question (compounds A3).

**Fix:** in the pendingAsk branch, special-case `/quit` (and probably
`/q`) to fall through to command dispatch after resolving the pending ask
with an empty answer.

## LOW

### A6. Shell-tool timeout kills direct children only (`builtin_tools.cpp:193`)

On timeout the reaper `kill(cch, SIGKILL)`s each direct child, but a
child's own descendants (e.g. `grep` spawning nothing, but editors/test
runners that fork) survive. The children do `setpgid(0,0)` so the group id
is known.

**Fix:** `kill(-pgid, SIGKILL)` (the process group) instead of per-pid
kills; capture the pgid from the first child.

### A7. `mapRow` assumes non-null role (`context_manager.cpp:96`)

`m.role` is assigned from `sqlite3_column_text` without a null check
(while content/tool_call_id are checked). A NULL role row (hand-edited
DB) would construct from a null pointer — UB. Cheap guard, same pattern
as the neighboring lines.

## Verified-clean areas (no action)

- `processAsyncBatch` dispatch loop: park sites route popped messages
  through `enqueueRequest` (Fix A landed); block-5 catch paths erase the
  Done entry (Fix D landed); the list-vs-vector curl-pointer stability
  rationale is documented and correct.
- `runPipeline` (shell tool): argv-only execvp, no `system()`/`sh -c`;
  timeout + SIGKILL + partial-output envelope; the 25ms nanosleep paths
  are bounded waits, not spins.
- `getHistory` ordering: `ORDER BY id DESC LIMIT ?` + reverse, with the
  comment explaining why — unchanged as required.
- `seedUsageFromSnapshot`: corrupt-KV values are caught and degrade to 0.
- Busy pairing: BusyChanged now comes exclusively from turn
  admission/drain (turnSink) — the Fix E failure class is dead.

## Recommended order

1. A1 (rotate + scrub keys — do this before any further commits)
2. A3 + A5 (deadlock pair — small, same area)
3. A2 (TLS verification)
4. A4, A6, A7 (hardening)

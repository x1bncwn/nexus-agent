# Codebase Audit — 2026-09-17 (re-audited 2026-09-20)

Originally audited at HEAD 129b5ce; re-audited 2026-09-20 at HEAD
18ef14c after the async-engine, rendering, SSE, and hardening commits.
Line numbers verified against the current files.

## Status summary

| ID | Finding | Status (2026-09-20) |
|----|---------|--------------------|
| A1 | Live API keys in git | PARTIAL — untracked now; still in HISTORY → rotate |
| A2 | TLS verification disabled | RESOLVED |
| A3 | Shutdown deadlock on pending ask_user | RESOLVED |
| A4 | Silent persistence failure | RESOLVED |
| A5 | /quit answers a pending question | RESOLVED |
| A6 | Timeout kills direct children only | RESOLVED |
| A7 | mapRow null-role UB | RESOLVED |

## CRITICAL

### A1. Live API keys — scrubbed from the tree, still in git history. Rotation MANDATORY.

**Fixed since the original audit:** `config.json` is no longer tracked
(removed from the index and ignored via `.gitignore:6` in 4ab5e48);
`.claudex-profile.json` is ignored (`.gitignore:13`). `git ls-files`
confirms neither is tracked at HEAD, so no key ships with the tree.

**Still open:** the keys live permanently in git HISTORY — the pickaxe
(`git log --all -S nvapi-`) hits 83bac9a (initial commit: keys added)
and 4ab5e48 (removal). Five distinct keys leaked: four in config.json
(plus its 4-key pool) and `.claudex-profile.json`'s `NVIDIA_API_KEY`,
which duplicates pool-3's key. **Rotate all of them at NVIDIA.** If the
repo will ever be shared, also rewrite history (git filter-repo);
otherwise rotation alone closes the exposure.

## HIGH

### A2. TLS certificate verification — RESOLVED (verified)
All five curl sites set VERIFYPEER 1L / VERIFYHOST 2L explicitly
(llama_client.cpp:934, 1093, 1349, 1652, 2477). The only opt-out is the
per-provider `insecure_skip_tls_verify` knob — default false, loud
config-parse warning, self-signed dev endpoints only.

### A3. Shutdown deadlock while ask_user pending — RESOLVED
`Agent::stop()` (agent.cpp:222–242) resolves any pending ask
(`set_value("")` under `askMutex_`) BEFORE joining the worker, then
aborts in-flight HTTP (`cancelCurrent`) and wakes the mailbox
(`concurrency::stop`). The comment cites A3 explicitly.

## MEDIUM

### A4. ContextManager failure was silent — RESOLVED
`ok()` accessor (context_manager.h:48) is checked at Agent construction
(agent.cpp:30), so a failed DB open now surfaces instead of persisting
nothing quietly.

### A5. /quit while a question is pending answered the question — RESOLVED
main.cpp:1670–1681: `/quit` and `/q` are exempted from answer-routing;
the pending ask is resolved empty (worker unwinds) and the text falls
through to command dispatch.

## LOW

### A6. Shell timeout killed direct children only — RESOLVED
builtin_tools.cpp:196 kills the process GROUP (`kill(-cch, SIGKILL)`);
children `setpgid(0,0)` at line 109 so pgid == child pid.

### A7. mapRow assumed non-null role — RESOLVED
context_manager.cpp:97 null-checks `role` like its neighboring columns.

## Fresh-sweep notes (code landed since the original audit)

- **M2 robustness parity — CLOSED in code.** The async
  (`processAsyncBatch`) path carries the full repair stack:
  NudgePending with tailored nudges mirroring generate()
  (llama_client.cpp:3966–4105), synth-envelope fallback at nudge
  exhaustion (4016–4022), pre-nudge firstTurnRaw saved for WARN
  correlation (3685–3688), finish_reason=length auto-continue
  (3549–3576), SSE terminal-chunk synthesis (3474–3490). Remaining:
  one live smoke against NIM to confirm end-to-end.
- **Loadtest DB isolation — VERIFIED.**
  scripts/loadtest/config.loadtest.json points at
  scripts/loadtest/loadtest.db, honoring the 18ef14c data-integrity
  rule (never the production DB).
- **Uncommitted ClickableParagraph rework (src/main.cpp +27/−11) —
  reviewed, sound.** Mouse events are now handled entirely in the
  subclass: the base's mouse path called set_focus(true) on press,
  which surfaces the IME on soft-keyboard terminals (Termux) and
  swallowed taps. Clicks now use a 3-cell Manhattan tolerance (touch
  jitter), and in-bounds motion is consumed. Documented trade-off:
  tool-result rows no longer support drag-selection. Nit: the new
  comment block appears twice in the diff (copy-paste artifact).

## Verified-clean areas (carried forward)

- processAsyncBatch dispatch loop: park sites route popped messages
  through enqueueRequest (Fix A); block-5 catch paths erase the Done
  entry (Fix D); list-vs-vector curl-pointer stability documented.
- runPipeline (shell tool): argv-only execvp, no system()/sh -c;
  timeout + group SIGKILL + partial-output envelope; bounded waits.
- getHistory ordering: ORDER BY id DESC LIMIT ? + reverse — unchanged.
- seedUsageFromSnapshot: corrupt-KV values degrade to 0.
- Busy pairing: BusyChanged exclusively from turn admission/drain —
  the Fix E failure class is dead by construction.

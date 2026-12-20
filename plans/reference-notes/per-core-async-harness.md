# Per-core shared-nothing async harness (pastebin) — reference notes

Source: <https://pastebin.com/4te2SvcH>, retrieved 2026-12-03. One file,
~1,450 lines of C++20. The banner calls it "production-grade"; it is a
**sketch**: the SSE parser is a placeholder, the fan-out path is a demo
directive, and the turn caps are 8/4. Read it for the architecture, never
as a correctness reference.

## What it is

One pinned reactor thread per core, each owning its sessions, timers,
libcurl `CURLM`, and subprocess pipes — no shared mutable state between
cores. Cores talk through per-direction lock-free SPSC rings; an ingress
thread submits work. The pieces:

| Piece | Shape | Note |
|---|---|---|
| `CoreReactor` | epoll + timerfd + eventfd + `curl_multi_socket_action` | curl's socket/timer callbacks register into the same epoll |
| Session identity | 64-bit generational handle: 8b core, 24b slot, 32b generation | stale handles fail `lookup()` — ABA-safe cross-core addressing |
| Payload transfer | intrusive refcounted `PayloadBuffer`, queued by pointer | "zero-copy" across queues only |
| Cross-core mesh | `inboxes[dst][src]` SPSC rings, 2,048 envelopes | one ring per direction, per pair |
| Load choice | power-of-two random cores, pick lower `sessions + 2*transfers` | lock-free telemetry reads |
| Deadlines | single-level 512-slot wheel, 10 ms tick | 5.12 s horizon; longer deadlines are only re-checked each lap |
| Streaming | incremental SSE line parser fed from the write callback | appends raw `data:` JSON in the demo, no delta extraction |
| Subprocess tools | `fork` + pipe, pipe registered in epoll, reaped on EOF | non-blocking; `waitpid(WNOHANG)` on the briefly-blocking path |
| Fan-out | parent sets `WaitingForChildren`, children ack immediately, results join at the parent | child ack exists so the parent can cancel mid-flight |
| Failure | cascading `CancelSession` down the tree; partial join on parent timeout | timed-out children get error results, the parent continues |

## Where nexus-agent already stands

Our engine is the same integration shape in **one** worker:
`processAsyncBatch` is a single `curl_multi_wait` multiplexing the mailbox
eventfd, curl sockets, job pipes, and subagent fds/deadlines. We already
have deadline providers for jobs and subagents, staged TERM→KILL with
spill files, owner fences, and a real SSE adapter (`sse_adapter.*`).

What is genuinely different:

| Topic | Paste | nexus-agent |
|---|---|---|
| Execution | N pinned reactors, shared-nothing | one worker thread + ordered mailbox |
| Session identity | generational handles | session-id strings; child lanes keyed by name |
| Large payloads | refcounted pointer handoff | ownership + copies inside the worker |
| Child wait | parent deadline → partial join | foreground waves pump until **every** child finishes or the operator cancels; background children have deadlines |
| Cancellation | cascades through the envelope tree | per-child cancel + `cancelAllBackground`, no parent wave deadline |
| Curl handles | pooled easy handles | `curl_easy_init` per request (connection cache lives on the multi handle) |
| Backpressure | ingress rejects on full ring; deferred outbox is unbounded | mailbox is unbounded; curl-multi gives natural socket backpressure |

## Portable ideas, ranked

1. **Partial join for foreground subagent waves.** The paste arms a
   parent-side deadline; on expiry it injects per-child timeout results,
   cancels the laggards, and lets the parent advance. Our `runParallel`
   loop (src/tools/subagent.cpp, "Union pump until every live child
   finishes") has no wave deadline — a child that neither stalls nor
   finishes holds the parent indefinitely. Port the seam already used by
   jobs: a wave deadline on the `nextDeadlineMs()` union, then synthesize
   `Error: subagent wave deadline` results and cancel the remainder.
2. **Generational child-lane handles.** The UI's `childLanes` map keys on
   session ids; a late event from a torn-down child can only be rejected
   by string comparison today. A `(slot, generation)` handle would make
   "stale event after cancel" structurally impossible. Low urgency, clean
   once lane churn grows.
3. **Easy-handle pool.** A small pool with `curl_easy_reset` removes
   per-request init/cleanup churn. Connections already survive on the
   multi handle, so this is allocation hygiene, not a transport win.
4. **Per-core mesh.** Not for the TUI today: one worker keeps ordering
   simple and is easier to reason about. Revisit only if parallel
   subagent waves become CPU-bound or the UI needs off-thread renderers;
   the paste is a map for that migration (handles + SPSC + per-core
   curl/pipe ownership).
5. **Telemetry-driven placement.** The power-of-two least-loaded choice
   is a nice default if cores ever host independent sessions. Our
   per-run `cpu_probe` is the seed of the telemetry side.

## What NOT to copy

- **`execl("/bin/sh", "sh", "-c", cmd)`** — violates our argv-only
  `execvp` security boundary (`shell` tool, AGENTS.md). The no-shell-string
  rule is deliberate; never regress it for convenience.
- **Turn caps 8 (root) / 4 (child)** — lower than the 64-round cap that
  just bit a legitimate 4-hour turn. The paste is not a source for loop
  limits; see the section below.
- **The SSE parser** — appends raw `data:` JSON to the assembled text and
  has no delta/usage/tool-call handling. Ours is strictly better.
- **The "hierarchical" timer wheel** — single-level, 5.12 s horizon at a
  10 ms tick; fine for a sketch, and our deadline-provider seam already
  covers the wait without a wheel.
- **Unbounded `deferred_outbox_`** — retries at the loop top with no cap;
  under saturation it grows without bound.
- **`fork` + pipe demo** — our JobRegistry is stronger (staged kill,
  bounded rings, spill, owner fence, settle routing).
- **`@@FANOUT@@` and hardcoded health/tool commands** — scaffolding.

## Loop-limit design note (2026-12-03 investigation)

The live log for the 64-round exhaustion (session `s-20261203-070555`)
shows a **productive** turn, not a runaway: 65 rounds, 120 tool calls
(1.8/round avg, 5 max), 12:12 → 16:25. The cap counts rounds, not calls,
and every child `LlamaClient` has its own independent copy.

Reference defaults:

| Harness | Default | At the limit |
|---|---|---|
| opencode | no limit (`steps` optional) | tools disabled, forced text-only summary |
| kimi-code | no limit (the 1000-step default was removed; `max_steps_per_turn` unset/0 = unlimited) | configurable |
| Claude Code | unlimited interactively; `--max-turns` is print-mode only | early exit |
| deepseek-harness | no numeric cap | repeat-tool-reminder at 3/5/8 consecutive identical calls |

Recommendation, smallest first:

1. Make the cap configurable (`inference.max_tool_rounds`, 0 = unlimited);
   default the **main** agent high (≈500) or unlimited, children ≈100.
2. At the limit, force a final answer instead of erroring (opencode's
   max-steps contract) — an error envelope throws away the turn's value.
3. Cap **calls** separately (≈1,000/turn) since fan-out varies; rounds
   alone do not bound cost.
4. Add a tree budget (≈300 rounds across a wave) so parallel children
   cannot multiply an unbounded main.
5. Port dsh's repeat guard (hash name + normalized args; warn at 3/5/8,
   hard stop only on no-progress) plus a wall-clock/token budget — that
   catches true runaways in minutes, long before any round cap.

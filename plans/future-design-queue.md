# Future design queue — every idea preserved, never silently dropped

Standing rule (operator, 2026-10-14): queued design plans are never lost in a
handoff rewrite. This file is the durable registry; the handoff references it.
Items are worked in the operator's priority order; completed items get a
landed-commit reference and stay for the record.

## 1. MessageBuffer transcript redesign — THE architectural item
The operator's verdict (2026-10-14): "none of this is the message buffer
design." Replace the widget-tree walk + compensating patches (trio paras,
once-per-reply park, sticky holds, offscreen dirty pumps) with the
qt-irc-test model:
- raw buffer per part; format ONCE into an immutable formatted buffer;
- appends format only the new part (O(new bytes) per delta by construction);
- dirty = explicit full reformat from raw (rare, structural events only);
- per delta ONLY the active tail renders; reads only from formatted;
- collapse/expand = show/hide a formatted buffer (trivial, reliable mid-stream);
- scroll = a window over fixed content-y; CPU residuals die by construction.
Reference: ~/claude/qt-irc-test/src/ui/messagebuffer.h. Supersedes the
incremental CPU/scroll patches. Status: designed, NOT started.

## 2. Degenerate-block CPU (diagnosed; dies under item 1)
Single-block reasoning streams (no \n\n closes) → the open tail = the whole
stream → O(n²) per delta. Live-measured 95-100% CPU pegged (PID 19324,
NEXUS_OFFSCREEN=1, 2026-10-14). The MessageBuffer redesign makes this
O(new bytes) by construction. If needed before item 1 lands: incremental
renderMarkdown for the open tail (the agent's documented direction).

## 3. Drag-scroll snap-back — Phase 1 fix in HEAD, needs phone verify
The sticky hold (manualHold) + clamp unification landed (phone-traced
evidence: the 20:39:39 stale-offset re-arm annihilated the user's position).
Verify with NEXUS_TRACE_SCROLL=1: drag with soft KB hidden must hold; if it
still snaps, the [scroll] lines name the firing path.

## 4. Steer-row bounce (scroll plan Issue 2) — unimplemented
Rows below an active thinking segment ride height oscillations (the tail
para's visible=!empty flip). Phone-trace not yet caught it; harness cannot.
The scroll plan's fix: tail-para 1-row floor + monotonic pin guard between
park events. May die entirely under item 1.

## 5. /models dialog focus flow — three defects
Opens unfocused (must tab to it), no navigation keys inside the list (must
tab through every model), no focus return to the input line after picking.
Fix: open→set_focus, arrow/enter navigation, close→restore input focus.

## 6. Tap-to-expand on reasoning blocks (operator, future)
Per-block focusable + focus-tied toggle — revisit the C1 focusable gates.
Under item 1 this becomes a formatted-buffer show/hide + the focus plumbing.

## 7. Subagent NAVIGATOR UI (pre-revendor follow-up queue, operator-approved)
MessageBuffer port from qt-irc-test src/ui/messagebuffer.h (per-child keyed
buffers of raw messages + formatted cache + dirty flags — children accumulate
reasoning/output LIVE and the UI swap reads the buffer directly); Stack +
Widget::visible main-area swap; global keys ctrl+x + arrows; session-bound
renderer; children persist as main-sub-N in SQLite. PLUS: mid-turn settle
delivery; foreground-timeout→auto-background; interactive-stall watchdog (45s
+ (y/n) patterns, CC LocalShellTask.tsx:46-104); background subagents (runner
detach + synthetic injection, opencode task.ts:227-265).

## 8. P1/P2 close-out verifications (pre-revendor leftovers)
Live NIM smoke of the three transport guards (zombie-SSE, appdata watchdog,
transient rotate); reasoning-title SSE check.

## 9. Inter-agent switchboard (operator, 2026-10-14 PM)
A shared buffer agents can communicate back and forth through — a durable
message channel readable on command. Context: the operator runs multiple
agents in this repo (their live GLM agent + opencode sessions); handoffs
currently ride the handoff file + this queue. A switchboard would be a
structured buffer (possibly a file or SQLite table keyed by agent/session)
where an agent can post findings/plans/verdicts and another can read them on
command (e.g., a `switchboard` tool: read/post/mark-read). Natural fit: ride
the MbPart/TranscriptBuffer model (parts keyed by agent; formatted-once
reads). NOT designed yet — an idea preserved per the standing rule.

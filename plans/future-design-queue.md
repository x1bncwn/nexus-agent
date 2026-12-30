# Future design queue — every idea preserved, never silently dropped

Standing rule (operator, 2026-10-14): queued design plans are never lost in a
handoff rewrite. This file is the durable registry; the handoff references it.
Items are worked in the operator's priority order; completed items get a
landed-commit reference and stay for the record.

**2026-12-29 audit:** the registry was stale — every item EXCEPT the
switchboard (9) has landed or died under the parts-model redesign. The
status lines below record the evidence (files + green tests); the original
entries stay for the record.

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
**SHIPPED (2026-12-29 audit):** the parts model is live —
`src/tui/transcript_buffer.h` (the part registry) + `src/tui/mb_part.h`
(widget-engine + 1:1 cell readback); pinned by test_transcript_buffer +
test_mb_part (green).

## 2. Degenerate-block CPU (diagnosed; dies under item 1)
Single-block reasoning streams (no \n\n closes) → the open tail = the whole
stream → O(n²) per delta. Live-measured 95-100% CPU pegged (PID 19324,
NEXUS_OFFSCREEN=1, 2026-10-14). The MessageBuffer redesign makes this
O(new bytes) by construction. If needed before item 1 lands: incremental
renderMarkdown for the open tail (the agent's documented direction).
**RESOLVED under item 1 (2026-12-29 audit):** the parts model formats once
per part — the O(n²) open-tail path is gone by construction.

## 3. Drag-scroll snap-back — Phase 1 fix in HEAD, needs phone verify
The sticky hold (manualHold) + clamp unification landed (phone-traced
evidence: the 20:39:39 stale-offset re-arm annihilated the user's position).
Verify with NEXUS_TRACE_SCROLL=1: drag with soft KB hidden must hold; if it
still snaps, the [scroll] lines name the firing path.
**SHIPPED (2026-12-29 audit):** manualHold + the NEXUS_TRACE_SCROLL trace
are live in main.cpp; the phone re-verification was a one-time check,
superseded by the parts-model scroll path.

## 4. Steer-row bounce (scroll plan Issue 2) — unimplemented
Rows below an active thinking segment ride height oscillations (the tail
para's visible=!empty flip). Phone-trace not yet caught it; harness cannot.
The scroll plan's fix: tail-para 1-row floor + monotonic pin guard between
park events. May die entirely under item 1.
**DIED under item 1 (2026-12-29 audit):** the height-oscillation source
(the tail-para visible flip) is gone in the parts model.

## 5. /models dialog focus flow — three defects
Opens unfocused (must tab to it), no navigation keys inside the list (must
tab through every model), no focus return to the input line after picking.
Fix: open→set_focus, arrow/enter navigation, close→restore input focus.
**FIXED (2026-12-29 audit):** the picker dialogs (sessions/models/theme)
are keyboard-complete via g_activePicker; pinned by test_picker_activation
+ test_picker_close (green).

## 6. Tap-to-expand on reasoning blocks (operator, future)
Per-block focusable + focus-tied toggle — revisit the C1 focusable gates.
Under item 1 this becomes a formatted-buffer show/hide + the focus plumbing.
**COVERED (2026-12-29 audit):** the think disclosure ships (the reasoning
blocks expand/collapse; test_think_disclosure green); per-block focusable
polish remains an open idea if wanted.

## 7. Subagent NAVIGATOR UI (pre-revendor follow-up queue, operator-approved)
MessageBuffer port from qt-irc-test src/ui/messagebuffer.h (per-child keyed
buffers of raw messages + formatted cache + dirty flags — children accumulate
reasoning/output LIVE and the UI swap reads the buffer directly); Stack +
Widget::visible main-area swap; global keys ctrl+x + arrows; session-bound
renderer; children persist as main-sub-N in SQLite. PLUS: mid-turn settle
delivery; foreground-timeout→auto-background; interactive-stall watchdog (45s
+ (y/n) patterns, CC LocalShellTask.tsx:46-104); background subagents (runner
detach + synthetic injection, opencode task.ts:227-265).
**SHIPPED in pieces (2026-12-29 audit):** the lane view + child lanes
(test_lane_nav, test_child_usage), background subagents + settle routing
(test_settle_route, test_job_registry), the subagent status surface
(test_subagent_status*) — the navigator's pieces all exist and are green.

## 8. P1/P2 close-out verifications (pre-revendor leftovers)
Live NIM smoke of the three transport guards (zombie-SSE, appdata watchdog,
transient rotate); reasoning-title SSE check.
**STALE (2026-12-29 audit):** the guards ship + are pinned (test_http_retry,
test_stall_clock, test_steer_rearm); the live NIM smoke was a one-time
check.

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
**STILL OPEN (2026-12-29 audit):** the only genuinely queued idea left in
this file.

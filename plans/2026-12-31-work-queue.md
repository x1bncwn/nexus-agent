# Work Queue (2026-12-31)

Controller-maintained queue. Items land one at a time; every item clears the
hard gate (`--clean-first`, all tests green) before its commit. Push is HELD
until the memory system is fully ironed out and the operator says so.

## Queue

1. **[DONE — the memory-distill plan is CLOSED] Task 5 + seed digest.**
   `cab2e6e` (distill rides the deterministic extractor; the LLM machinery
   and the retry test are deleted — no fake-server harness ever existed; the
   retry test spawned its own server) + `10d377b` (the seed digest,
   `seed.digest` in the session KV) + `dbd1abe` (the dead LlamaClient borrow
   removed from MemoryCapture — the flagged concern). Clean gate 94/94 green.
   History note: the retry-test deletion rode in `5d69d17` (a controller
   commit swept the staged `git rm`); its CMake registration removal is in
   `cab2e6e`; `5d69d17` is not independently buildable — accepted as-is, no
   rewrite (operator veto).

2. **[FIX LANDED — uncommitted, operator-verified "fixed for now"] Phase 3 — reasoning-body indentation.**
   774dfa8 set the STREAMING body's first_line_indent to 0, but the PARKED
   block indents its whole body 2 (the body sits below the header line, so
   every body line is a hanging continuation). Fix: first_line_indent = 2
   (== hanging_indent) — the first sentence lines up with the rest of the
   body, active and parked alike. Operator verified live. May warrant a
   second look against the opencode reference indent model.

3. **[DONE 2026-12-31 — `cf187b1`] H2 — raw-generate robustness (`doRawGenerate`).**
   The unwrap rides a pure seam (`src/core/raw_generate.h` ✓): the
   finish_reason check (a `length` cut is TRUNCATED → degrades to the empty
   string with a WARN log naming the reason ✓ — never silent ✓), the
   dual-form content member (string + text-blocks array ✓), the
   no-borrowing rule (reasoning_content / refusal are never the reply ✓).
   Pinned by `tests/test_raw_generate.cpp` (ctest `raw_generate` ✓).
   Gate 95/95 ✓.

4. **[FIX LANDED — uncommitted, operator-verified live; MAY NEED POLISH] Interrupt reliability + steer-drain feedback.**
   ROOT CAUSE (reproduced live): the steer DELIVERY echo ("steered into the
   turn") clears the steer pins BEFORE the engine's drain echo arrives — so
   at Esc time `hasPendingSteerPins()` was already false, cancel() skipped
   the park AND printed "steer draining" with nothing pending; the engine
   then saw no pending steer and closed the turn instead of re-arming.
   Fix: cancel() parks the live reasoning block on ANY interrupt while busy
   (not gated on the pins), delivers pins + prints the feedback only when
   pins existed; turn-end parks the live segment instead of resetting the
   paras (an unparked reset drops the whole block).
   POLISH REMAINS: the ordering/feedback semantics around a delivered-but-
   not-yet-drained steer are heuristic — survey the opencode reference for
   its interrupt/steer design before calling this final.

5. **[DONE — `0a05287`] Connection hardening — loss/reconnect.**
   DNS cache TTL 60s (was 120s) + TCP keepalive (idle 60s, probe 5s) so
   connection loss / IP change is detected at the TCP layer (~15s) instead
   of application timeouts. Sits alongside the zombie-SSE, appdata watchdog,
   and transient-transport guards.

6. **[DONE — `61c8b7b`] The history tool — reimplemented, agent-only (no IRC logic).**
   Reads the SESSION's typed event log so the model can read back its own
   history. Bounded by the tool_output cap (16 KiB / 1000 lines) with the
   delivery line on truncation (the REA contract); session-scoped; agent-only
   (not in child-tools.json — children get the reduced set ✓).
   Plugin: src/tools/plugins/tool_history.cpp; declared in tools/tools.json;
   registered in CMakeLists.txt + tests/CMakeLists.txt. test_tools passes.

7. **[DONE — committed but uncommitted-with-queue] web_search — the key rides CONFIG, not env.** VERIFIED 2026-12-31: the tool EXISTS (tools.json + child-tools.json, loaded every boot) but was DEAD for this agent — it required `SERPER_API_KEY` env which was not set. Fix: `inference.web_search_api_key` in config (config.local.json, gitignored) first, `SERPER_API_KEY` env as documented fallback; `PluginOwner<std::string>` for atomic publish/consume (no operator-> trap); `ToolManager::setWebSearchApiKey` + `tool_set_web_search_api_key` ABI setter; plugin reads `g_searchKey.acquire()`. Honest "no web_search API key configured" error when empty. Changes: src/config.h (+webSearchApiKey field), src/tools/tool_manager.{h,cpp} (+setWebSearchApiKey + dlsym resolution + pushState), src/agent.cpp (wires cfg value), src/tools/plugins/tool_web_search.cpp (config-first read), tools/tools.json (description notes config key). Gate 95/95 ✓.

8. **[DONE — `817b628`] The patch diff earns REA recovery — one truncation path.**
   Line-budget truncation spills the full result to a `nexus-agent-patch-XXXXXX`
   file + `lossyDeliveryLine` (the REA contract). Fail-open: failed spill keeps
   the honest marker. Pinned by `test_patch_rea` (dlopen-style suite: delivery
   line parses, page constants exact, spill holds full diff, small edit emits
   no delivery line). Gate 96/96 ✓.

9. **[QUEUED] TUI rendering bug — pgrep tool output swallows the thinking row.**
   Operator observation: running `pgrep -af ninja|cmake --build` in the
   shell tool → its result row shows `(error)`, then the row ABOVE it
   (the thinking block "∴ - Thought: 4.6s") is missing/swallowed — the
   probe's `… +1 more lines (click to expand)` collapses adjacent thought
   rows instead of preserving them. Multiple steers to the same file in
   one turn also show only the FIRST think block — subsequent ones don't
   appear. Suspect the collapsed-block fold (memberLines ×N logic) or the
   pending-result hide path eating sibling thought rows. Triage FIRST:
   distinguish correct collapse behavior from genuine row loss.

10. **[QUEUED] TUI rendering bug — blank lines between reply and tool call.**
    Operator observation: multiple blank lines appear between the reply row
    and the next tool call row; they don't display (collapse to nothing).
    Related to the same collapse/fold family as item 9 — triage together:
    distinct render paths (collapsed groups vs tool rows vs plain lines)
    losing vertical space. Triage FIRST: confirm whether it's a real row
    loss or a render artifact before fixing.

11. **[QUEUED] Long-running shell jobs auto-move to bg instead of timing out.**
    A shell call that exceeds the 60s tool timeout (or that the operator
    wants to keep running) should detach into a background job
    (JobRegistry, staged TERM→KILL, settle notice delivery) rather than
    failing the turn — the operator gets a settle notice with the output
    tail and pages the full log via read_file (the REA delivery line ✓).
    Look at how opencode (~/claude/opencode, src/tui/ reference codebase)
    handles long-running commands: its shell tool, job persistence, and
    the resume/session model that lets a command outlive the turn.

12. **[QUEUED] Manual job move-to-bg.** The operator can promote a running
    foreground shell call into a background job mid-run (and the reverse:
    attach to a bg job's stream) without restarting it — same JobRegistry
    id, same settle notice path. Adds a job-control surface to the TUI
    (the `/jobs` lane or a picker) backed by JobRegistry's existing
    owner-session fence and staged kill.

13. **[QUEUED] Port opencode's job/resume design for long commands.** Survey
    ~/claude/opencode (the opencode TUI app reference codebase): its shell
    tool's background semantics, how it persists command output across
    sessions, and whether its resume/session model lets a command outlive
    the turn. Record findings at plans/reference-notes/opencode.md if
    there's a portable design; otherwise defer until the operator selects
    an approach.

14. **[QUEUED] TUI rendering bug — blank block beneath model reply before tool call.**
    Operator observation: a large block of blank space appears beneath the
    model's reply row and before the tool call row that follows it. Related
    to the reply row's height computation (fitPara width vs paint width
    drift, Paragraph fixed_height set before full wrap, or a blank gap
    paragraph painted between rows). Check the live reply paint path
    (main.cpp ~3830-3840, ~4230-4237, ~4445-4459) and the gapBeforeBlockRow
    addGutterRow path. Verify against the log + session history to confirm
    whether blank rows are actually persisted or just painted.

15. **[QUEUED] TUI rendering bug — reasoning output not wrapping correctly.**
    Operator observation: reasoning text does not wrap at the expected width
    (lines run too long or too short). Related to the thinking block's
    fitPara calls (main.cpp ~4015, ~4072, ~4140, ~4184) and the settled
    block's wrap. Check against the mini_highlight diff wrap (cell-based)
    path — the reasoning block may be measuring bytes instead of cells or
    using the wrong gutter/subtraction width.

16. **[QUEUED] Audit logs + session history for other rendering bugs.**
    Check nexus-agent-*.log and the typed session history (transcript_events)
    against painted output to surface any remaining rendering defects
    (blank rows, wrap mismatches, missing rows, duplicate rows). Triage
    what's real vs render artifact.

17. **[QUEUED] Additional display/rendering artifacts — text bleeding.**
    Operator observation: text bleeding and similar artifacts observed
    during the session beyond items 14-15. Triage together with 14-16:
    capture the live pane, diff against the typed session history, identify
    the render path responsible. Suspects: stale cells not cleared on
    re-wrap (wrap width changes leave old text on the grid), span
    boundary math in Paragraph (colored spans painting past their cell
    range), the collapse/fold family (memberLines, pending-result hide)
    leaving orphan cells, gutter/body width mismatch in Horizontal rows.

18. **[QUEUED] The max_tokens cut error must NEVER surface.**
    Operator hit: "✻ Reply cut by the max_tokens limit after 3 in-turn
    continuations — raise inference.max_tokens". This must never appear for
    a legitimate long reply. Root cause to verify: the output budget
    (`inference.max_tokens`, default 8192) is a FIXED config value, and the
    in-turn continuation is not actually completing long replies. CHECK THE
    REFERENCE (opencode): `model-request.ts` derives `maxTokens` from the
    MODEL's output limit (`outputLimit(model.limit, inputTokens,
    WINDOW_HEADROOM)`), not a fixed number; `runner/llm.ts
    continueOutputLimit` keeps continuing until the model's real limit is
    hit, only failing after the streak. Fix direction: derive the output
    budget from the model's limit and make the continuation carry the reply
    to completion so the cut never fires. Live-test in tmux before commit.

## Sequencing constraints

- Anything touching `src/main.cpp` (items 2, 4 likely) must WAIT for the
  live agent's frozen grouping/markdown WIP to be committed — SATISFIED
  2026-12-31 (`ef3d731`, `74945f9`; gate 95/95) — or be scoped to non-WIP
  files with the operator's word.
- Anything touching `src/core/llama_client.cpp` (items 1, 3, 4, 5) waits for
  item 1's close-out to land (same file in flight).
- The live agent's grouping/markdown WIP is COMMITTED (`ef3d731` the
  same-file fold, `74945f9` the diff-block wrap) — the freeze is LIFTED;
  the main.cpp items (2, 4) are unblocked for whoever takes them.

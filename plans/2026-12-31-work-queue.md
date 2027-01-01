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

2. **[QUEUED] Phase 3 — reasoning-body indentation bug.**
   First sentence of paragraphs over-indented in particular. Lead hypothesis
   (operator): TUI padding AND the model's own indentation stacking.

3. **[DONE 2026-12-31 — `cf187b1`] H2 — raw-generate robustness (`doRawGenerate`).**
   The unwrap rides a pure seam (`src/core/raw_generate.h` ✓): the
   finish_reason check (a `length` cut is TRUNCATED → degrades to the empty
   string with a WARN log naming the reason ✓ — never silent ✓), the
   dual-form content member (string + text-blocks array ✓), the
   no-borrowing rule (reasoning_content / refusal are never the reply ✓).
   Pinned by `tests/test_raw_generate.cpp` (ctest `raw_generate` ✓).
   Gate 95/95 ✓.

4. **[QUEUED] Interrupt reliability + steer-drain feedback.**
   Operator report: "interrupt is not working reliably." Triage FIRST:
   distinguish the by-design behavior (a steer pending at Esc DRAINS into the
   turn and keeps it open; a second Esc kills it) from a genuine defect
   (cancel path, re-arm stall class, UI stuck busy).
   Operator refinement (2026-12-31): the drain path MUST give visible
   feedback — something like "escape again cancels the turn" — so the
   two-step Esc is discoverable and the first Esc never feels like a no-op.
   The feedback line is a requirement even if triage finds no defect in the
   cancel path itself. Surface: main.cpp (Esc routing / queuedPrompts /
   steer) — subject to the frozen-WIP constraint above.
   Operator symptom (2026-12-31, the ESC variant): Esc WITH a pending steer
   — reasoning SOMETIMES CONTINUES IN THE ORIGINAL BLOCK (above the steer
   line) instead of opening a fresh one below. Same class as the
   2026-10-22 steer-during-thinking report: the drain/re-arm path must
   park the live thinking block (collapse before the drain) so post-Esc
   reasoning opens fresh below the steer line ✓.

5. **[QUEUED] Connection hardening — loss/reconnect.**
   Resilience to connection loss and reconnection, e.g. network switching
   (WiFi -> 5G, IP change mid-stream). Audit the existing three stacked guards
   (zombie-SSE low-speed limit, appdata watchdog, transient rotate/retry x2)
   against the gaps: in-flight reconnect/resume after an IP change, connect-
   phase DNS/IP churn, retry coverage for the non-streaming request phases.

6. **[QUEUED] The history tool — reimplemented, agent-only (no IRC logic).**
   The 2026-12-07 removal stands on its facts (the crash trigger — the
   shared_ptr use-after-free, since fixed at the TYPE level by PluginOwner<T>
   and pinned by test_tool_abi_atomic ✓), but the capability gap is real:
   the projection truncates tool results and the typed log is the only
   complete record — with no tool, the model cannot read it back (the
   full-diff recovery ask rides the same gap ✓). Reimplementation: a
   `history` plugin reading the SESSION's typed events (the transcript_events
   table / session_fold ✓), bounded by the tool_output cap ✓ + the delivery
   line on truncation ✓ (the REA contract ✓); session-scoped (the owner
   fence ✓); the qt-irc-test original's surface ported AGENT-ONLY
   (plans/reference-notes/qt-irc-test.md ✓). The child-tools decision
   rides with it (children get the reduced set ✓).

7. **[QUEUED — SCOPED BY OPERATOR RULING] web_search — the key rides CONFIG,
   not env.** VERIFIED 2026-12-31: the tool EXISTS (tools.json +
   child-tools.json, loaded every boot) but is DEAD for this agent — it
   requires the `SERPER_API_KEY` environment variable (plugin-side getenv ✓),
   which is NOT set here; every call errors (the error path live-verified
   end-to-end ✓). The key lives in `/home/nexus/.bashrc` — user nexus is the
   qt-irc-test bot's user ✓ (the value stays there; this agent never reads
   it ✓). OPERATOR RULING: tools that require a key must be configurable
   WITHOUT extra environment variables — the key rides the config overlay
   (config.local.json ✓ gitignored ✓ — the project's key convention ✓),
   config-first with the env as the documented fallback. Also: the success
   path is UNTESTABLE offline today (the serper URL is hardcoded, no
   injectable seam ✓) — the rewrite adds the seam (the loopback-fake
   pattern ✓).

8. **[QUEUED] The patch diff earns REA recovery — one truncation path.**
   Operator finding (2026-12-31): the patch tool's 200-line diff budget is
   a bespoke FINAL truncation — "... +N more diff lines omitted" with no
   spill and no delivery call ✓ — the full diff is UNRECOVERABLE (git
   recovers only uncommitted edits to tracked files ✓). Fix: mirror the
   proven REA pattern ✓ — the inline head stays; on overflow the FULL
   result spills to a nexus-agent-patch-XXXXXX file (the shell's mkstemp
   convention ✓) + the in-band path notice + lossyDeliveryLine
   (tool_output.h ✓ — the ONE source ✓); fail-open (a failed spill keeps
   the honest marker ✓ — never a fake path ✓). Pinned by a dlopen-style
   suite: the delivery line parses ✓, the page constants are exact ✓, the
   spill holds the full diff ✓; a small edit emits NO delivery line
   (absence is the contract ✓). RELATED SURFACE (the operator's "multiple
   truncation paths" remark — scope is the operator's call ✓): the
   projection layer (boundToolResult ✓ 16KiB/1000 lines) cuts any tool's
   result with no spill/delivery ✓; the shell escapes it only because the
   plugin spills first ✓.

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

# DeepSeek-harness → nexus-agent ports (2026-09-22)

Reference source: ~/claude/deepseek-harness — DeepSeek's all-plugin Cordis
agent harness. Their subsystems docs are the ground truth:
docs/subsystems/{subagent,jobs,shell,subprocess,compaction,web,skills}.md.

## Landing order (chosen, high-value first)

Progress:
- 2026-09-22 [DONE, 8e8b5f9] #1 compaction pruner/trigger/400-classification.
- 2026-09-24 [DONE] #5 jobs runtime — JobRegistry (src/core/job_registry.*):
  shell-N ids, 256KiB/16KiB ring with absolute-offset chunks + lossy reads
  naming complete-stream spill files, owner-session fence, admission cap
  (10 running per owner), staged TERM(→2s)→KILL, settle-first-wins with
  waited-settles suppressed (dsh `awaited`), settle notice as a synthetic
  user PromptRequest. Tools: shell background:true, job_output (wait flag,
  [stderr] section, "[status: …]" line), job_list, job_kill. Pump runs at
  the top of every processAsyncBatch iteration; idle park at 150ms while
  jobs live. NOT ported: remote/browser roster streams + controller (no
  remote seam here), JobEvent fan-out (in-process consumers only), the
  `log` channel (implemented, unused by shell jobs), removal/explicit GC
  (records live for the process lifetime). Live-verified end-to-end via
  the harness jobcall mode incl. the notice-becomes-a-turn flow.
- 2026-09-24 [DONE] #4 shell hardening — tail-retention + complete-stream
  spill files (kept on truncation, notice in-band + envelope), first-cause
  markers (timedOut/signal/exitCode independent; "[timed out after Nms]",
  "[killed by signal: X]", "[exit code: N]" — exit marker last),
  NEXUS_* ambient-env scrub in the child, staged group kill TERM(60s)→
  KILL(+2s grace). NOT ported yet: promote-on-timeout→job (needs #5 jobs
  runtime); sandbox info fields (no sandbox seam in this codebase).
- 2026-09-23 [DONE] #3 web tools — web_policy.{h,cpp} + web_fetch (SSRF
  resolve-validate-pin, NAT64 incl. unconditional 64:ff9b::/96 WKP check,
  same-origin-only redirects re-validated per hop, 4MiB/64Ki-char caps,
  non-2xx-is-a-result, verbatim trust notice + truncation footer) +
  web_search rewritten to the multi-query contract (queries 1-5, round-
  robin URL-dedup merge capped at 8, untrusted-notice + cite trailer).
  Divergences documented in web_policy.h: no turndown DOM (single-pass
  O(n) HTML→text scanner, no depth-cap needed), no iconv (latin-1 widen
  only, loud-fail otherwise), serper stays the only search provider (the
  harness's provider registry is config we don't need yet). Live-verified
  against example.com via the harness's new webcall mode; 15/15 tests.
- 2026-09-23 [DONE] #2 skill loader — qt-irc-test port as the parser base,
  deepseek catalog+body two-phase on top: SKILL.md registry under
  ~/.config/nexus-agent/skills + .nexus/skills (project wins), catalog in
  the standing system prompt, bodies on demand via the `skill` tool.
  Live-verified end-to-end against the fake SSE server (skillcall mode +
  DUMP_REQ request-mirroring hook, both landed in the harness). 14/14 tests.
  Spec-adjustment: root dirs did not include repo `.agents/skills` (kept
  .nexus/skills only — single project convention); the digest-diff and
  speculative-prefetch refinements are deferrable since our context is
  rebuild-per-turn, not append-only.


1. **Compaction upgrades** (packages/compaction/*):
   - tool-result pruner BEFORE summarization: results >8192 chars → head
     4096 + "[... middle pruned ...]" + tail 1024; prune AT envelope
     assembly (we re-read history each turn — simpler than their log-edit);
     NEVER split a tool_call/tool_result pair at the fold boundary.
   - trigger formula: floor(min(W*0.8, W - reserved - headroom(65536))).
   - prompts/compact.md gains the "merge into a single consolidated
     summary if a prior <compacted-summary> block exists" line verbatim.
   - Overflow recovery: provider 400 context-length error → one maximal
     balanced-head compaction + retry once (classify as CONTEXT_WINDOW_
     EXCEEDED in http_retry).
2. **Skill loader** (packages/skill/skill-filesystem): catalog-of-names only
   in the prompt (digest-diffed), `skill` tool re-reads the bundle per call
   and returns <skill_content> + resources root line. Roots: repo .agents/
   skills + skills/ dirs, then ~/.config/nexus-agent/skills/.
3. **web_fetch + multi-query web_search** (packages/web/*): SSRF guard
   (reject non-public IPs incl. DNS64-mapped private v4), pinned resolution,
   same-origin-only redirects, byte/time caps, non-2xx IS a result; the
   untrusted-content wrapper text + "cite the URLs" trailer are
   load-bearing safety — port verbatim.
4. **Shell hardening** (packages/shell/*): tail-retention + spill file,
   first-cause markers (timedOut/aborted/signal/exitCode distinct fields),
   NEXUS_* env scrub before child exec, staged process-group kill (TERM →
   KILL after grace), promote-on-timeout→job (needs #5).
5. **Jobs runtime** (packages/jobs/*): ring-buffered per-job output +
   dual cursors, <kind>-N ids, job_output/job_list/job_kill tools, settle
   notice as user message; lives INSIDE the Agent actor (no new threads).
   Substrate for subagents + long shell runs.
6. **Subagent one-shot spawn/fork** (packages/subagent/*): child =
   LlamaClient with own session_id, parent's history copied via
   `INSERT ... SELECT` up to the last complete turn, filtered getToolsJson,
   maxDepth (default 1, carried in the session row), ToolEvent for the
   parent UI lane.

## Explicitly NOT ported (spec asserted and skipped)

- packages/workflow (JS-VM orchestration) — subagents+jobs cover it.
- packages/{browser-use,computer-use} — provider-registration shims for
  MCP servers; no MCP client here (revisit if MCP lands).
- packages/bundle — Cordis profile layering; our config.json + overlay
  covers it.
- packages/typert — TS RPC descriptor layer; our UI backflow is in-process.
- packages/terminal (persistent PTY) — only relevant if we add a terminal
  tool; bookmark signalForeground/inspectActivity for then.
- packages/context/{time,file-reference}: session-mention + time-in-step
  injection — add only on explicit request; pollutes history.

## Open questions for the operator

- Do we want the sandbox/ packages (bwrap/Landlock, workspace-write +
  approved escalation)? Real answer to "tools run with your privileges".
```
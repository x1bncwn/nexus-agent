# Audit of recent changes — 2026-12-23

**Scope:** the 6 commits after the 2026-12-22 defect audit (`db5a637..HEAD`:
8b1c1dc, 87d1608, eb479dc, f5f3273, 96c02a9, 4a35636) + the uncommitted
working tree. Read-only; no `nexus-agent.db` rows touched. The prior audits
(2026-12-15, DEFECT_AUDIT_2026-12-22) are NOT re-audited — their verdicts
stand; this pass checks what landed SINCE them and whether their open items
were addressed.

**Verification status:** STATIC ONLY. The clean gate was NOT completed — the
shell tool rejected every chained/background shape during this session
(operator is fixing it). The copy at `tmp/audit-src-1223/` is configured and
its tests build reached ~155/369 before the kill; ctest never ran. The gate
is owed before any fix lands (repo hard rule).

---

## Findings

### F1 — HIGH (security/hygiene): `config.openrouter.json` carries LIVE keys, untracked, NOT gitignored

`git status` shows `?? config.openrouter.json` (earlier in the session the
same file appeared as `config.opencode.json` — renamed by a concurrent
session mid-audit). It carries a real OpenRouter `sk-or-v1-…` key and a real
NVIDIA `nvapi-…` key in plaintext. `.gitignore` covers `config.json`,
`config.local.json`, `config.json.bak/.new/.sav/.backup` — but NOT
`config.<name>.json` generally. One `git add -A` and live keys are committed.
It also references `db_path: nexus-agent.db` (the production DB).

**Fix:** add a gitignore rule (e.g. `config.*.json` with a negation for the
template/example files, or explicitly `config.openrouter.json`), or move the
file to `config.local.json`'s overlay slot. The keys should be considered
exposed-in-working-tree; rotation is the operator's call.

### F2 — HIGH (live defect, unfixed): the 12-22 D-series is STILL OPEN; the live config triggers D1

`setModel` (llama_client.cpp:554) still does
`for (auto& p : config_.providers) p.model = model;` — writing the chat pick
onto EVERY provider, role-reserved included. D2 (resolveContextWindow over
the FULL vector at :447 and :598), D3 (catalogProviderFor takes the FIRST
provider's catalog id at :94-100), D4 (listModels dials `providers[0]` at
:1170-1171) are likewise unchanged. The 12-22 audit's remediation order
items 1-3 are not started.

The live `config.openrouter.json` makes this concrete: `openrouter-1` (role
assistant) is first, `nim-distill` (role distill) second, so D4/D3 are masked
BY ORDER today — but ONE picker click (D1) overwrites the distiller's
`nvidia/nemotron-3.5-lightning-30b-a3b` with the chat pick, and the distiller
then runs a non-distill-tuned model with thinking ON (the block's
`disable_thinking` stays, but the model changes under it). D2 is live NOW:
the distill block declares no `max_context_tokens`, so no shrink from it —
but any reserved provider that declares one shrinks the chat ceiling.

`role_models` (f5f3273) does NOT fix D1: it only sets the LOAD-TIME default
for a reserved block with no explicit model; `setModel`'s overwrite loop
still clobbers at runtime. (Ordering inside `applyProviderBlock` is correct:
`role` is parsed at :79 before the role_models application at :93, so the
role tag is known — the mechanism works; it just doesn't reach the runtime
clobber.)

**Fix (as the 12-22 audit sketched):** gate the loop on
`isGeneralPoolRole(p.role)`; scope both `resolveContextWindow` calls and
`catalogProviderFor`/`listModels` to `generalProviderPool`. Tasks 3-5 of the
config-interface plan are the planned home.

### F3 — MEDIUM: `comment_*` documentation keys validate ONLY at two of three levels

f5f3273 added `"patternProperties": {"^comment_": {}}` beside
`additionalProperties: false` at the ROOT and the INFERENCE block — but NOT
on the PROVIDER block (schemas/config.schema.json, the `providers` items
schema ends at :335-340 with only `additionalProperties: false`).
`config.example.json:29,34,41,54,67` carries `comment_*` keys INSIDE provider
blocks. The load validates the MERGED config; whether example-shaped configs
pass depends on valijson's precedence — the test
(`test_comment_keys_validate`, test_config_role_models.cpp:226) covers root
+ inference + one provider comment key, but the provider-block schema itself
lacks the patternProperties, so a provider comment key is rejected by
`additionalProperties: false` unless the patternProperties was added there
too (it was NOT — verified at :335-346). The example config would fail
validation on a `HAVE_VALIJSON` build.

**Fix:** add the same `patternProperties` to the provider items schema.
(Verify against valijson precedence before/after; the test must pin the
provider level explicitly.)

### F4 — MEDIUM: the X-RateLimit-Reset wait does not advance the backoff index — bounded, but note the interaction

8b1c1dc: on pool exhaustion the wait order is Retry-After → X-RateLimit-Reset
(capped 120s, `kRetryWaitCapMs`) → stepped curve. The reset branch does NOT
increment `req.rateLimitedAttempts` (deliberate — "server-directed wait, not
a curve step"), but the ATTEMPTS backstop (`asyncRetryAttempts`, 16) still
bounds the loop, and the budget-exhausted error now names the reset window
("resets in Xh Ym"). Pure-logic pins exist (`parseRateLimitResetMs`,
`resetWaitMs` in http_retry.h; test_http_retry extended). Assessment:
CORRECT as built; the only sharp edge is that a daily-quota reset (hours out)
is capped to 120s and retried against until attempts run out — the honest
envelope says so. No defect; recorded for the log-reading future.

### F5 — LOW: the think-ack decoupling (4a35636) is correct but has a coverage gap on the subagent path

`modelVisibleToolResult` (tool_output.h:411) is applied at the live plugin
path (llama_client.cpp:4189) and the replay projection
(session_projection.cpp:138) — both pinned (test_tool_output case 21,
test_session_projection). BUT the subagent result paths
(llama_client.cpp:4275 wave, :4283 single) push the child's final body
WITHOUT the policy. Children DO have the `think` tool
(tools/child-tools.json:165), and a child's LAST action can be a `think`
call — its final body would then be the think tool's result text, which the
parent's model sees raw. In practice the child's final reply is prose (the
engine's final step is tool-free), so the exposure is narrow; the replay
path (which the child's own resume uses) IS covered. Recorded as a hardening
note, not a live defect.

Also: the memory distiller still sees "noted." in its input (the commit
message acknowledges this as harmless).

### F6 — LOW: uncommitted `src/main.cpp` thinking-indicator reads `providers[0]` — same first-provider smell as D3/D4

The working-tree diff (12 lines, ~:1988) computes `thinkingOn` from
`cfg.llama.providers[0]` — the RAW vector, not the general pool. With a
distill provider first, the status bar would report the DISTILLER's thinking
state for the chat surface (and `disable_thinking: true` there would hide the
indicator while chat thinking is on). Same class as D3/D4; fix together with
them. Not committed yet — flag before commit.

### F7 — INFO: the config-interface pass is Tasks 1-2 of 8

Done: the writer (eb479dc, well-built: fsync + directory fsync + rename as
the single commit point, member order preserved, missing-file-is-error, the
pins are strong) and role_models + the L3/overlay-shadow warns + comment_*
(schema) (f5f3273). NOT done: Task 3 (pool-scoped setModel/listModels — the
D-series fix), Task 4 (pick persistence through the writer — note the writer
currently has ZERO production callers: grep shows `saveConfigKeys` only in
tests; the picker still writes only the in-memory mirror, main.cpp:4129/4547
= D5), Tasks 5-8 (role-aware picker, /config browser/UI, docs). The plan's
own Review Focus #3 (the persistence shadow) is unreachable until Task 4.

### F8 — INFO: 96c02a9 (stale binaries) confirms the AGENTS.md rule bites

`libtool_skill.so`/`libtool_think.so` were committed stale in e1fcd79 and
refreshed a day later. The tracked-binary rule is real; any plugin-touching
change must rebuild + commit the .so in the same commit.

---

## Verified-good (this pass)

- `config_writer.cpp` — the atomic-swap mechanism is textbook-correct:
  read → verbatim `.bak` → typed parse → patch (traversal-through-non-object
  is a FAILURE, intermediate objects auto-created, remove is idempotent) →
  PrettyWriter 2-space → `.new` + fsync → rename → directory fsync (best
  effort, documented) → `.bak` deleted. Every failure path unlinks the temp
  files; the original is untouched until the rename. The 6 pins match the
  plan's Review Focus 1/2/6.
- `role_models` application ordering (role parsed before the map is
  consulted; explicit block model wins; general pool never touched) —
  correct per the code and the test.
- The L3 warn + overlay-shadow warn fire at load (observed live in the
  per-run logs copied into the tree: the overlay-shadow WARN appears in
  `nexus-agent-1798044912.log` etc.).
- The X-RateLimit-Reset header capture (case-insensitive, both headers,
  per-attempt clear) + the decision order + the budget-exhausted message.
- The think-ack decoupling's two pinned sites.

## Owed before any commit

1. The full clean gate (copy build + ctest) — blocked this session by the
   shell tool; re-run once it's fixed.
2. F1 (gitignore the live-key config) — operator decision on key rotation.
3. F3 (provider-level comment_* patternProperties) — one-line schema fix +
   extend the test.
4. F2/F6 — the D-series fix (Tasks 3-5) is the planned home; do not patch
   `setModel` ad hoc.
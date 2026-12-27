# Nexus-Agent Defect Audit — 2026-12-22

**Scope:** Static audit, then verification. The audit pass was read-only; the follow-up (C1's fix + this document's verification pass) is the working tree's uncommitted change set. No database rows touched. The original audit's claims were re-verified line-by-line on 2026-12-22 — every finding below now carries a verified status; five of the original nine were REFUTED (stale line refs or misread control flow), one was NARROWED, and the verification pass itself surfaced the D-series (the role/pool configuration leak class).

**Covered:** All C++ headers/sources under `src/` (excluding vendored `third_party/`), all ~90 unit tests under `tests/`, build configuration (`CMakeLists.txt`, `tests/CMakeLists.txt`), configuration loader (`src/config.*`), tool manifest (`tools/tools.json`), and schema (`schemas/`).

**Method:** Line-level review of engine (`llama_client.cpp`), JSON primitives (`json_util.h`, `json_repair.h`), tool-call gates (`tool_call_parse.h`, `assistant_reply.h`), history writer (`history_message.h`), reply classification (`reply_parse.h`), compaction (`context_compaction.h`), provider/rotator/pool (`provider.h`, `api_key_rotator.*`, `provider_pool.h`), retry policy (`http_retry.h`), stall/clock (`stall_clock.h`), SSE (`sse_state.h`, `sse_adapter.h`), session fold/projection (`session_fold.h`, `session_projection.h`), token accounting (`token_accounting.h`), tool manager/ABI (`tool_manager.*`, `tool_abi.h`), job registry (`job_registry.*`), settle route (`settle_route.h`), memory capture (`memory_capture.h`), model catalog (`model_catalog.h`), config (`config.*`), agent orchestration (`agent.*`), main TUI (`main.cpp`), MCP (`mcp/*`), plugins (`tools/plugins/*`), and all tests.

---

## Executive Summary

The codebase is **well-engineered with a strong defensive culture**. There is an extensive system of pinned contracts (tests that encode past defects), an atomic `PluginOwner<T>` ABI fix, an attempts-only retry budget, a structured single-writer history model, and zombie-stream guards. Surface defect density is low.

However, the audit surfaces **several genuine defect classes**:

| Severity | ID | Finding | File(s) | Status (2026-12-22 verification) |
|----------|----|---------|---------|----------------------------------|
| CRITICAL | C1 | Two plugin globals remain raw function-pointer pairs (cross-thread data race) | `tool_ask_user.cpp`, `tool_self_prompt.cpp` | **FIXED 2026-12-22** — atomic slot pairs; contention pin added (teeth proven: the old shape tears at ~27% under the same hammer; ctest `tool_abi_atomic` PASS 9.0s). FULL clean gate re-run owed before any commit claim. |
| HIGH | H1 | `emitReplyAndLog` invokes `emit()` without a null check | `llama_client.cpp:4543` | **NOT A DEFECT** — the guard exists; corrected in place below. |
| MEDIUM | H2 | Sync `doRawGenerate` has no length-cut handling (a clipped compaction summary ships as complete) | `llama_client.cpp:1384-1485` | **REAL, narrowed** — see the H2 correction below. |
| HIGH | H3 | `retryAfterThisAttempt` never populated | `llama_client.cpp:3349` | **REFUTED** — populated at :891-896 via `CURLOPT_HEADERDATA` + `retryAfterHeaderCallback` (:731), consumed at :1008/:1059. |
| LOW | M1 | Flat tool-call parse gate lacks id synthesis | `tool_call_parse.h:144` | **REFUTED as a live defect** — the flat gate has ZERO production callers (definition + tests only); the LIVE gate (`parseNativeToolCallEntry`, assistant_reply.h:116-124) synthesizes `call_<index>`. |
| LOW | M2 | `salvageFromContextOverflow` unguarded `operator[]` on `content` | `llama_client.cpp:2659` | **REFUTED** — the `getString(m,"content")` + empty→drop guard (:2648-2649) runs first; a message with no/empty `content` never reaches :2659. |
| LOW | M3 | Session id written UI / read worker | `agent.h:363` | **NARROWED** — every in-flight request carries `sessionIdSnap` (:1976, :3512), so history rows cannot drift mid-turn. The residual is the 2026-12-15 P2 #4 remainder: `persistUsageSnapshot(currentSessionId_)` (:1262) persists under the LIVE field, not the request's snap — a mid-turn session switch seeds the new session's gauge with the old session's last response. |
| LOW | M4 | No process-wide subagent cap | `tools/subagent.*` | **REFUTED as stated** — children do not receive the `subagent` tool (child-tools.json has none), so the wave can never nest at the default `max_depth=1`. Only an operator-raised `max_depth>1` reopens it (hardening note, not a defect). |
| LOW | L3 | No config-level WARN when a provider block lacks `api_url` | `config.cpp:79-83` | **VALID, narrowed** — a block inherits the top-level `inference.api_url`; the silent rotator drop (:219-221) only hits a block with NO url of its own AND no top-level default. |
| MEDIUM | D1 | `setModel` overwrites EVERY provider's model — including role-reserved ones (the picker clobbers the distill provider's model) | `llama_client.cpp:553-554` | **REAL (found in the 2026-12-22 picker recon)** — see D-series below. |
| MEDIUM | D2 | `resolveContextWindow` floors over ALL providers at init/:597 — a small role-reserved window shrinks the CHAT rotation | `llama_client.cpp:446,597` | **REAL** — the rotation is the general pool (`rebuildKeyPool`:484-486) but the floor reads the full vector. |
| MEDIUM | D3 | `catalogProviderFor`/:94 returns the FIRST provider's catalog id — a distill provider first in config scopes the CHAT catalog resolution | `llama_client.cpp:94-100` | **REAL** — same class. |
| MEDIUM | D4 | `listModels`/:1150 lists from `providers[0]` — a distill provider first lists the DISTILL endpoint's models in the picker | `llama_client.cpp:1150-1151` | **REAL** — same class. |

---

## CRITICAL

### C1 — Two plugin globals remain raw pointers (use-after-free race)

**Files:** `src/tools/plugins/tool_ask_user.cpp:17-18`, `src/tools/plugins/tool_self_prompt.cpp:18-19`

The 2026-12-11 audit converted EIGHT plugin-injected collaborators to `PluginOwner<T>` (a type with no `operator->`, making the read-through trap a compile error). Two collaborators were missed:

- `tool_ask_user.cpp`:
  ```cpp
  NexusToolAskFn g_ask = nullptr;
  void* g_askUserData = nullptr;
  ```
- `tool_self_prompt.cpp`:
  ```cpp
  NexusToolSelfPromptFn g_selfPromptFn = nullptr;
  void* g_selfPromptUserData = nullptr;
  ```

These are published non-atomically (the host calls `setAskHandler`/`setSelfPromptHandler`, and `ToolManager::pushStateToPlugins` runs on the UI thread after session switches — `agent.cpp:324`, `agent.cpp:614`, `agent.cpp:638`, `agent.cpp:994`) and consumed non-atomically on the worker thread inside `tool_execute`. A session switch that republishes these while `ask_user`/`self_prompt` is executing on the worker produces a torn `(fn, userData)` pair — a formal data race (UB), even though today's published values are constant for the process lifetime (the Agent's trampolines, set once in the ctor) so no *observable* use-after-free exists yet.

**VERIFICATION VERDICT (2026-12-22):** the implementation is **CORRECT** — the atomic slot is the right primitive for function pointers (`PluginOwner<T>`'s refcount copy is meaningless for code pointers; what must be atomic is the PAIR), the ABI signature is unchanged, the host side is untouched, the binaries are rebuilt, and the strengthened pin (sequential pair-consistency + cleared-slot honesty) passes against the REAL host-loaded binaries. **TEETH PROVEN:** the pre-fix shape, compiled as an out-of-tree probe and hammered with the SAME fixture shape, tears at a **~27% rate** (6251 torn of 23552 calls, `/tmp` probe, deleted after) — the pin's invariant is exactly the detector. Necessity: real-but-latent today (constant values), exploitable the moment any future change republishes a DIFFERENT pair (per-session handler, shutdown clearing) — the slot makes that defect unbuildable.

**Evidence:** `grep` over `src/tools/plugins/` confirms the other eight collaborators (`g_jobs`, `g_ctx`, `g_skills`, `g_runner`, etc.) all use `PluginOwner<T>::acquire()`/`publish()`, while these two do not.

**Fix:** Publish/consume these through an atomic. The simplest correct form matching the existing contract is `std::atomic<NexusToolAskFn>` and `std::atomic<NexusToolSelfPromptFn>` (C++11 atomic free functions work on function pointers), with `g_askUserData`/`g_selfPromptUserData` folded into a small atomically-published struct. The `PluginOwner<T>` compile-time guard (`operator->` deleted) does not apply to function pointers, so an `std::atomic` is the right primitive here.

---

## HIGH

### H1 — `emitReplyAndLog` invokes `emit()` without a null check

**File:** `src/core/llama_client.cpp:4533-4576`

**VERIFICATION (2026-12-22): NOT A DEFECT.** The guard exists at the flagged line. The audit's own draft contained the correction inline; this entry is retained as the record that H1 was re-checked and closed. No change needed.

### H2 — Length-cut exhaustion: Info row fires but malformed-parse path still runs; sync path silent

**File:** `src/core/llama_client.cpp:3646-3669` (async) and `~2055-2069` (sync `generateRaw`)

Plan A.3 (2026-10-19, honest length-cut surfacing) is implemented on the **async** path:

```cpp
if (nexus::lengthCutExhausted(finishReason, cutWithoutDone,
                              req.continuationCount)) {
  const std::string msg = nexus::lengthCutExhaustedMessage(req.continuationCount);
  Logger::log("[length-exhausted] ...", Logger::WARN, "llama_client");
  if (auto is = infoSinkSnapshot()) is(msg);
}
```

**VERIFICATION (2026-12-22), narrowed the claim.** The async half is **REFUTED**: the Info row fires (:3646-3654) and the FALL-THROUGH IS THE DESIGN — the cut text is REAL content (the A.3 ruling: "content never lost; the cut is real content, not garbage"). The "misdiagnoses as malformed" concern is weaker than stated: the length-continue mechanism (:3568-3600) retries a clipped reply in-turn up to 3 times, so exhaustion implies FOUR consecutive cuts. The REAL residual is the **sync** half: `doRawGenerate` (the compaction summarizer + memory distiller path, :1384-1485) reads `message.content` (:1481) and never looks at `finish_reason` — a summary clipped by `max_tokens` ships as complete, silently degrading compaction quality. Severity narrowed HIGH→MEDIUM (a clipped summary is degraded prose, not a crash; the sliding-window fallback exists). The original entry's `~2055-2069` line references were stale.

**Fix (when scheduled):** in `doRawGenerate`, read `choice.finish_reason`; on "length", log a WARN and mark the returned summary as truncated (so the compaction's consumer knows the boundary).

### H3 — `retryAfterThisAttempt` is never populated; origin `Retry-After` hints ignored

**File:** `src/core/llama_client.cpp:3345-3361`

```cpp
auto retryAfterHint = ApiKeyRotator::parseRetryAfter(req.retryAfterThisAttempt);
```

**VERIFICATION (2026-12-22): REFUTED.** The field IS populated: cleared and bound as `CURLOPT_HEADERDATA` on every attempt (:891-896), captured by `retryAfterHeaderCallback` (:731, :957), consumed into the result at :1008/:1059, parsed at :3349. The original audit's "grep confirms no writer" was false — the writer is the CURLOPT binding, not an assignment. No change needed.

---

## MEDIUM

### M1 — Flat tool-call parse gate lacks `call_<index>` synthesis (replay divergence risk)

**File:** `src/core/tool_call_parse.h:69-146`

`parseToolCallEntry` (the flat gate) does **not** synthesize `call_<index>` for missing/null/empty ids. Line 144: `out.id = std::string();` — empty id allowed. The nested gate (`parseNativeToolCallEntry` in `assistant_reply.h:78-124`) **does** synthesize per the 2026-12-15 P1 ruling:

```cpp
if (id.empty()) id = "call_" + std::to_string(entryIndex);
```

**VERIFICATION (2026-12-22): REFUTED as a live defect.** `parseToolCallEntry` has **ZERO production callers** — the only references are its definition (tool_call_parse.h:69) and its unit test (tests/test_tool_call_parse.cpp). The LIVE entry gate for BOTH carriers is `parseNativeToolCallEntry` (assistant_reply.h:78), which synthesizes `call_<entryIndex>` (:116-124) per the 2026-12-15 P1 ruling; `classifyReply` routes every reply through it. The divergence scenario requires a production call through the flat gate, which does not exist. The flat gate is dead-but-tested code; removing it is a cleanup decision, not a defect fix.

### M2 — `salvageFromContextOverflow` uses `operator[]` on `content` without `HasMember` guard

**File:** `src/core/llama_client.cpp:2638-2668`

```cpp
rapidjson::Document copy;
copy.CopyFrom(req.messages[i], copy.GetAllocator());
middle.push_back(std::move(copy));
...
rapidjson::Value& contentV = m["content"];   // line 2659
contentV.SetString(...);                       // line 2660
```

**VERIFICATION (2026-12-22): REFUTED.** The read at :2659 only runs after :2648-2649 — `getString(m, "content")` (a FindMember-based, non-asserting read returning "" when absent) plus `if (content.empty()) continue;`. A message with no `content` member, a non-string `content`, or an empty-string `content` is DROPPED at :2649 and never reaches the `operator[]`. The guard the audit demanded is one line above the flagged line. No change needed.

### M3 — `Agent::sessionId_` is a plain `std::string` (thread-safety)

**File:** `src/agent.h:363` (`std::string sessionId_;`), `llama_client.h:142` (`setSessionId` plain write)

`sessionId_` is written on the UI/main thread (via `/session` switching, `setSession`) and read on the worker thread (`LlamaClient::setSessionId` snapshots it at turn build time; `appendEvent` writes use the current session). A session switch mid-turn can mismatch the in-flight request's `sessionIdSnap` against the DB writes, causing transcript events to land under the wrong session or the request to read the wrong session's history.

`ContextManager` itself serializes SQLite writes under `dbMutex_`, so corruption is unlikely, but **logical session drift** is possible: events for turn N (session A) could be written under session B if the operator switches sessions while a turn is in flight.

**VERIFICATION (2026-12-22): NARROWED.** The history-drift half is REFUTED: every in-flight request carries `sessionIdSnap` (a deep snapshot taken at request admission, :1976; the usage call passes it at :3512), so a mid-turn switch cannot re-file history rows. The RESIDUAL is the 2026-12-15 P2 #4 remainder: `persistUsageSnapshot(currentSessionId_)` (:1262) persists under the LIVE session field, not the request's snap — a session switch between a response's arrival and the usage write seeds the NEW session's gauge with the OLD session's last response. Impact: a wrong persisted gauge seed (self-corrects on the new session's first response). The `setSession` gate on `turnLive_` the original entry cites as "partially done" does not exist at `Agent::setSession` (:594-625) — switching mid-turn is allowed by design (the transcript replay handles it). Minimal fix when scheduled: pass the request's `sessionIdSnap` into `persistUsageSnapshot` alongside the live field and write the gauge under BOTH (or gate the seed write on `snap == live`).

### M4 — No process-wide cap on total concurrent subagents (fork-bomb risk)

**File:** `src/tools/subagent.{h,cpp}`, `src/tools/plugins/tool_subagent.cpp`

**VERIFICATION (2026-12-22): REFUTED as stated.** The recursion premise is false at default config: children receive `child-tools.json` (subagent.cpp:621), which does NOT include `subagent` — a child cannot spawn a grandchild. `max_depth` is enforced at BOTH dispatch sites (:685-690, :902-904) against the KV-recorded depth, and `maxParallel_` bounds each wave (:717-726) AND the background promote path (:963-969). With the default `max_depth=1`, subagents are depth-1 leaves, full stop. A process-wide cap would only matter if the operator raises `max_depth` — noted as a hardening option for that config, not a live defect.

---

## LOW

### L3 — No config-level WARN when a provider block lacks `api_url`

**File:** `src/config.cpp:79-83`

**VERIFICATION (2026-12-22): VALID, narrowed.** A provider block with no `api_url` of its own inherits the top-level `inference.api_url` (config.cpp:75-80 — `applyProviderBlock`'s urlDefault), so the silent rotator drop (api_key_rotator.cpp:219-221) only hits a block with NO url from either source — i.e. a genuinely malformed config (no top-level default AND no block url). The original claim ("dropped silently, not at parse time") holds for exactly that case. Minimal fix when scheduled: one WARN at load time when a block's resolved url is empty.

---

## The D-series — role-reserved providers leak into the CHAT configuration surface (2026-12-22 picker recon)

**Root:** the role split (provider_pool.h, 2026-11-18) gave each reserved provider its OWN endpoint, key and model — but FIVE call sites in `llama_client.cpp` still read `config_.providers` as if it were ONLY the chat rotation. The chat rotation itself is correctly filtered (`rebuildKeyPool` :484-486 → `generalProviderPool`); everything else is not.

- **D1 — `setModel` clobbers every reserved provider's model** (:553-554). The operator picks a chat model from the picker (or `/model NAME`); the loop writes it onto EVERY provider, `role:"distill"` included. The distiller — deliberately parked on `nemotron-3.5-lightning-30b-a3b` thinking-OFF for its 0.3s answers — silently becomes whatever the operator's last chat pick was. The provider_pool.h banner's whole rationale (the distiller must not inherit chat-pool knobs) is defeated by one picker click. NOTE: `applySubagentModelOverride` (subagent.h:76-81) has the same shape — it is CORRECT there (the child's pool is a single-purpose copy, no role-reserved providers to preserve).
- **D2 — the context-window floor floors over reserved providers** (:446, :597). `resolveContextWindow(config_.providers, …)` reads the FULL vector; the distill provider's small window (30b models are often 8k-32k) shrinks the CHAT rotation's declared window — every chat request plans compaction against the wrong, smaller ceiling.
- **D3 — the catalog scope leaks** (:94-100). `catalogProviderFor` returns the FIRST provider's `catalog_provider`/`name`; a distill provider first in config scopes the CHAT model's models.dev lookup to the wrong provider entry.
- **D4 — `/models` lists the wrong endpoint** (:1150-1151). `listModels` dials `providers[0]` — with a distill provider first, the picker offers the DISTILL endpoint's roster for a CHAT model switch.
- **D5 — the AGENT's config mirror drifts** (main.cpp:4129, :4547). The picker and `/model` write `cfg.llama.model` on the UI side while `setModel` writes the engine — two writers for one fact; the mirror is used at save/load seams and can disagree with the engine's actual state.

**Why this class matters now:** the operator is actively growing the role surface (distill is live; the picker is the primary interface). Every new role multiplies the leak sites. The fix is ONE structural rule — *every chat-surface consumer reads the general pool, never the raw vector* — which is exactly what `rebuildKeyPool` already does.

**Fix sketch (one seam):** add `chatProviders(cfg)` (or reuse `generalProviderPool`) at the five sites: setModel's overwrite loop (skip `!isGeneralPoolRole(p.role)`), both `resolveContextWindow` calls, `catalogProviderFor`, `listModels`' endpoint pick. Pure, header-local, testable in `test_provider_pool.cpp` + `test_context_window.cpp`. The D5 mirror is a separate small fix (make `/model`+picker go through Agent only, drop the `cfg.llama.model` write).

---

## Test Coverage Gaps

| Area | Gap |
|------|-----|
| Length-cut exhaustion (async E2E) | Only pure-logic `test_length_cut.cpp` pins the helper; no engine-level pin that the Info row fires and the turn does not abort through the nudge loop |
| Length-cut (sync `generateRaw`) | No coverage at all — the path has no length handling |
| Flat-gate id synthesis (M1) | No test |
| `Retry-After` header population (H3) | No test — `retryAfterThisAttempt` is never set |
| Raw-plugin-global race (C1) | No test — `test_tool_abi_atomic.cpp` pins `PluginOwner<T>` but not the two missed globals |
| Session-switch vs. in-flight turn (M3) | No test |
| Subagent fork-bomb cap (M4) | No test |

---

## Verified-Correct Areas (no defects found)

These files/modules were reviewed and found consistent with their documented contracts:

- `src/core/json_util.h` — single parse policy, typed gate, type-checked reads ✓
- `src/core/json_repair.h` — scoped control-byte repair ✓
- `src/core/assistant_reply.h` — call-id synthesis ✓, `{}` empty-arguments ✓, atomic parse ✓
- `src/core/history_message.h` — single writer, `{}` not `""` ✓
- `src/core/length_cut.h` — pure logic, correct gate ✓
- `src/core/envelope_text.h` — `opensWithBrace` native-only gate ✓
- `src/core/reply_parse.h` — `classifyReply` pure ✓
- `src/core/provider.h` — doubles not floats ✓; data-driven knobs ✓
- `src/core/http_retry.h` — attempts-only budget, `kAsyncRetryAttempts=16` ✓
- `src/core/stall_clock.h` — wire-level aliveness clock ✓
- `src/core/sse_state.h` — fold + synthesize, `rawHead` preservation ✓
- `src/tools/tool_abi.h` — `PluginOwner<T>` no-`operator->` compile guard ✓
- `src/tools/tool_manager.cpp` — atomic loaded-set swap, permission gate before mutex ✓
- `src/tools/job_registry.h/.cpp` — worker-thread-only contract documented ✓
- `src/core/settle_route.h` — pure routing decision ✓
- `src/core/steer_coalesce.h` — notice breaks operator run ✓
- `src/core/token_accounting.h` — opencode-parity `contextTotal` ✓
- `src/core/context_compaction.h` — 85% ceiling, token-budget tail ✓

---

## Recommended Remediation Order (verified 2026-12-22)

1. **D1** — `setModel` must not write role-reserved providers' models (the picker clobbers the distill model). Small, one seam.
2. **D2** — the context-window floor must read the general pool only (both `resolveContextWindow` call sites).
3. **D3+D4** — `catalogProviderFor` + `listModels` must read the general pool's first provider.
4. **H2-residual** — `doRawGenerate` (sync compaction/distill summary): read `finish_reason`, mark a clipped summary honestly.
5. **M3-residual** — `persistUsageSnapshot` should write under the request's `sessionIdSnap`, not the live field alone.
6. **D5** — one writer for the model fact: `/model` + picker go through `Agent::setModel` only; drop the `cfg.llama.model` mirror write.
7. **L3** — one WARN at config load when a provider block's resolved url is empty.
8. Closed as refuted: H3, M1, M2, M4, H1 (verified in place above). C1 is FIXED with a contention-proof pin.

---

**Data integrity:** No `nexus-agent.db` rows were read or modified during this audit, consistent with the project's data-integrity rule. Test harnesses should use `scripts/loadtest/loadtest.db`, never the production DB.

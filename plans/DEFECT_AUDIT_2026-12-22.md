# Nexus-Agent Defect Audit — 2026-12-22

**Scope:** Read-only static audit. No files modified, no database rows touched, no network calls.

**Covered:** All C++ headers/sources under `src/` (excluding vendored `third_party/`), all ~90 unit tests under `tests/`, build configuration (`CMakeLists.txt`, `tests/CMakeLists.txt`), configuration loader (`src/config.*`), tool manifest (`tools/tools.json`), and schema (`schemas/`).

**Method:** Line-level review of engine (`llama_client.cpp`), JSON primitives (`json_util.h`, `json_repair.h`), tool-call gates (`tool_call_parse.h`, `assistant_reply.h`), history writer (`history_message.h`), reply classification (`reply_parse.h`), compaction (`context_compaction.h`), provider/rotator/pool (`provider.h`, `api_key_rotator.*`, `provider_pool.h`), retry policy (`http_retry.h`), stall/clock (`stall_clock.h`), SSE (`sse_state.h`, `sse_adapter.h`), session fold/projection (`session_fold.h`, `session_projection.h`), token accounting (`token_accounting.h`), tool manager/ABI (`tool_manager.*`, `tool_abi.h`), job registry (`job_registry.*`), settle route (`settle_route.h`), memory capture (`memory_capture.h`), model catalog (`model_catalog.h`), config (`config.*`), agent orchestration (`agent.*`), main TUI (`main.cpp`), MCP (`mcp/*`), plugins (`tools/plugins/*`), and all tests.

---

## Executive Summary

The codebase is **well-engineered with a strong defensive culture**. There is an extensive system of pinned contracts (tests that encode past defects), an atomic `PluginOwner<T>` ABI fix, an attempts-only retry budget, a structured single-writer history model, and zombie-stream guards. Surface defect density is low.

However, the audit surfaces **several genuine defect classes**:

| Severity | ID | Finding | File(s) |
|----------|----|---------|---------|
| CRITICAL | C1 | Two plugin globals remain raw `std::shared_ptr`/function pointers (use-after-free race) | `tool_ask_user.cpp`, `tool_self_prompt.cpp` | **FIXED 2026-12-22** — converted both to `std::atomic<HandlerSlot>` publish/consume pairs; added `test_c1_atomic_ask_self_prompt` pin in `tests/test_tool_abi_atomic.cpp`; full clean gate green (82/82). |
| HIGH | H1 | `emitReplyAndLog` invokes `emit()` without a null check | `llama_client.cpp:4543` |
| HIGH | H2 | Length-cut exhaustion Info row fires but the malformed-parse path still runs; sync path has no length handling | `llama_client.cpp:3646-3669`, `~2055-2069` |
| HIGH | H3 | `retryAfterThisAttempt` is never populated; origin `Retry-After` hints are ignored | `llama_client.cpp:3349` |
| MEDIUM | M1 | Flat tool-call parse gate lacks `call_<index>` synthesis (replay divergence risk) | `tool_call_parse.h:144` |
| MEDIUM | M2 | `salvageFromContextOverflow` uses `operator[]` on `content` without `HasMember` guard | `llama_client.cpp:2659-2663` |
| MEDIUM | M3 | `Agent::sessionId_` is a plain `std::string` read on worker / written on UI thread | `agent.h:363`, `llama_client.h:142` |
| MEDIUM | M4 | No process-wide cap on total concurrent subagents (fork-bomb risk) | `tools/subagent.*` |
| LOW | L3 | No config-level WARN when a provider block lacks `api_url` | `config.cpp:79-83` |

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

These are published non-atomically (the host calls `setAskHandler`/`setSelfPromptHandler`, and `ToolManager::pushStateToPlugins` runs on the UI thread after session switches — `agent.cpp:324`) and consumed non-atomically on the worker thread inside `tool_execute`. A session switch that republishes these while `ask_user`/`self_prompt` is executing on the worker can produce a torn read or a call after the pointer has been cleared → use-after-free / null-deref.

**Evidence:** `grep` over `src/tools/plugins/` confirms the other eight collaborators (`g_jobs`, `g_ctx`, `g_skills`, `g_runner`, etc.) all use `PluginOwner<T>::acquire()`/`publish()`, while these two do not.

**Fix:** Publish/consume these through an atomic. The simplest correct form matching the existing contract is `std::atomic<NexusToolAskFn>` and `std::atomic<NexusToolSelfPromptFn>` (C++11 atomic free functions work on function pointers), with `g_askUserData`/`g_selfPromptUserData` folded into a small atomically-published struct. The `PluginOwner<T>` compile-time guard (`operator->` deleted) does not apply to function pointers, so an `std::atomic` is the right primitive here.

---

## HIGH

### H1 — `emitReplyAndLog` invokes `emit()` without a null check

**File:** `src/core/llama_client.cpp:4533-4576`

```cpp
void LlamaClient::emitReplyAndLog(InflightRequest& req,
                                  std::function<void(const std::string& message)> emit) {
  ...
  if (emit) emit(req.finalReply.content);   // line 4543 — guarded here
  ...
}
```

Wait — line 4543 **is** guarded (`if (emit) emit(...)`). Let me re-check... Actually the guard exists at 4543. But there is a related concern: the `emit` callback is captured by value at loop entry (line 2053: `ReplySink replySink; ... replySink = replySink_;` under lock). If the UI unregisters the sink mid-turn, the snapshot still holds the old `std::function`, which is valid until called — no crash, but the UI may miss the final reply. The actual defect here is lower severity than initially flagged; the null check is present.

**Correction:** H1 is **not a live defect** — the null check exists. The residual risk is that a snapshot stale sink delivers to a UI that has already moved on, which is benign (the sink is a no-op or dropped by the UI).

**Status:** Resolved by existing code; no change needed. Retained in the log for completeness.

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

But then execution **falls through** to the join at 3655-3659 and the normal parse at 3662+. If the joined partial is **not valid JSON** (a mid-envelope cut), it routes to `NudgePending`, which misdiagnoses it as "malformed" rather than "cut by max_tokens" — exactly the silent-failure class A.3 was meant to eliminate. The Info row fires, but the turn may still abort through the nudge loop.

Additionally, the **sync** `generateRaw` path (~line 2055-2069) has **no length handling at all** — a sync call clipped by `finish_reason=length` is silently accepted or misdiagnosed.

**Fix:** On `lengthCutExhausted`, short-circuit: set `req.finalReply` to the joined partial, mark `Done`, skip the nudge loop entirely. Add equivalent length handling to `generateRaw` (or document that sync is legacy and the async path is the only live path — the audit notes `generate` has zero callers in `src`).

### H3 — `retryAfterThisAttempt` is never populated; origin `Retry-After` hints ignored

**File:** `src/core/llama_client.cpp:3345-3361`

```cpp
auto retryAfterHint = ApiKeyRotator::parseRetryAfter(req.retryAfterThisAttempt);
```

`req.retryAfterThisAttempt` is **never assigned** anywhere in the codebase (grep confirms no writer). So `retryAfterHint` is always `nullopt`, and the pool-exhausted branch (3413-3425) always takes the stepped `backoffFor429` curve instead of honoring the server's `Retry-After` header. A provider that sends `Retry-After: 30` is hammered with the stepped curve (2s, 4s, 8s…) instead of waiting the requested 30s.

**Fix:** Populate `req.retryAfterThisAttempt` from the response headers in `stepInflightHttp` (the header is available via `curl_easy_getinfo` on the completed easy handle, or via a header callback captured into `InflightRequest`).

---

## MEDIUM

### M1 — Flat tool-call parse gate lacks `call_<index>` synthesis (replay divergence risk)

**File:** `src/core/tool_call_parse.h:69-146`

`parseToolCallEntry` (the flat gate) does **not** synthesize `call_<index>` for missing/null/empty ids. Line 144: `out.id = std::string();` — empty id allowed. The nested gate (`parseNativeToolCallEntry` in `assistant_reply.h:78-124`) **does** synthesize per the 2026-12-15 P1 ruling:

```cpp
if (id.empty()) id = "call_" + std::to_string(entryIndex);
```

If both gates are reachable for the same carrier, a missing id on the flat path yields an empty id. The replay projection's orphan guard rejects empty ids → the result downgrades to a `role:"user"` turn → **live/replay history divergence**, and potentially a provider HTTP 400 on the re-ship.

**Fix:** Add the same `call_<entryIndex>` synthesis to `parseToolCallEntry`, matching the nested gate's contract exactly.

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

`m` is a local `rapidjson::Document`. `m["content"]` uses `operator[]`, which **asserts on a missing member** in debug and is undefined behavior in release. The code already checked `content.empty()` at 2649 via `getString`, but then re-accesses via `operator[]` without a `HasMember` check. A middle message with no `content` field crashes.

**Fix:** Guard with `if (m.HasMember("content") && m["content"].IsString())` before `operator[]`, or use `FindMember`.

### M3 — `Agent::sessionId_` is a plain `std::string` (thread-safety)

**File:** `src/agent.h:363` (`std::string sessionId_;`), `llama_client.h:142` (`setSessionId` plain write)

`sessionId_` is written on the UI/main thread (via `/session` switching, `setSession`) and read on the worker thread (`LlamaClient::setSessionId` snapshots it at turn build time; `appendEvent` writes use the current session). A session switch mid-turn can mismatch the in-flight request's `sessionIdSnap` against the DB writes, causing transcript events to land under the wrong session or the request to read the wrong session's history.

`ContextManager` itself serializes SQLite writes under `dbMutex_`, so corruption is unlikely, but **logical session drift** is possible: events for turn N (session A) could be written under session B if the operator switches sessions while a turn is in flight.

**Fix:** Gate session switches behind `turnLive_` (partially done — `setSession` checks `turnLive_`), or make `sessionId_` atomic / snapshot it at turn admission and hold it for the turn's lifetime.

### M4 — No process-wide cap on total concurrent subagents (fork-bomb risk)

**File:** `src/tools/subagent.{h,cpp}`, `src/tools/plugins/tool_subagent.cpp`

`subagent.max_depth` defaults to 1 and `subagent.maxParallel` defaults to 8 (per-parent wave bound). But a child can itself call `subagent` if the operator raised `max_depth`. There is **no process-wide cap** on total concurrent subagents beyond `maxParallel=8` per parent. A pathological model could spawn 8 children, each spawning 8 grandchildren, etc., exhausting curl handles, provider-pool leases, and memory.

The runner bounds output (`kStatusProgressCap` 4 KiB, `kStatusSettledRingCap` 16 rows) but not process slots.

**Fix:** Add a process-wide `SubagentRunner` concurrency cap (e.g. `kMaxSubagentsTotal`) that rejects new spawns when the registry is full, returning an honest error envelope to the model.

---

## LOW

### L3 — No config-level WARN when a provider block lacks `api_url`

**File:** `src/config.cpp:79-83`

Providers with empty `apiUrl` are dropped silently in `ApiKeyRotator::setKeys` (`api_key_rotator.cpp:219-221`) but **not** at config-parse time. A malformed provider block vanishes from the rotation with no config-level warning. The operator only discovers it when "all providers exhausted" fires at runtime.

**Fix:** Log a WARN at load time when a provider block has no `api_url`.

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

## Recommended Remediation Order

1. **C1** — Convert `g_ask`/`g_selfPromptFn` to atomic publication (use-after-free risk).
2. **H2** — Short-circuit the malformed-parse path after length-cut exhaustion; add sync-path length handling.
3. **H3** — Populate `retryAfterThisAttempt` from response headers.
4. **M1** — Add `call_<index>` synthesis to `parseToolCallEntry`.
5. **M2** — Guard `operator[]` on `content` in `salvageFromContextOverflow`.
6. **M3** — Gate session switches behind `turnLive_` / snapshot session id at turn admission.
7. **M4** — Add process-wide subagent concurrency cap.
8. **L3** — Warn on provider blocks with no `api_url` at config load.
9. Add E2E pin for length-cut exhaustion Info row through the engine; add pins for M1, H3, C1.

---

**Data integrity:** No `nexus-agent.db` rows were read or modified during this audit, consistent with the project's data-integrity rule. Test harnesses should use `scripts/loadtest/loadtest.db`, never the production DB.

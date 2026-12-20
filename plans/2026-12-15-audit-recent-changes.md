# Verification audit — the uncommitted change series (2026-12-03 .. 2026-12-15)

**Date:** 2026-12-15
**Auditor:** nexus-agent (READ-ONLY audit — no source changes, no git mutation, no in-repo build)
**Scope:** the working tree's uncommitted change set on top of `89d75d2`
(127 tracked files changed, ~9 005 insertions / ~4 982 deletions, plus 21 untracked
source/test/plan paths and the vendored `third_party/rapidjson/`).
**Method:** four parallel subagent review waves (JSON/transport, engine, tools/ABI, MCP/config/UI),
parent-side re-verification of every P1/P2 claim by direct code reading and by executable
probes compiled under `/tmp` (never in the repo), plus an isolated clean build + full ctest.

**Read-only discipline.** The repo was never built in place: CMake's POST_BUILD step copies
the freshly built plugins into `tools/lib/`, which would have rewritten the tracked binaries.
The gate ran in an rsync'd copy under `tmp/audit-src/`; `git status` was re-checked afterwards
and the working tree is unchanged. No DB rows were touched. No git mutation was performed.

---

## 0. The state this audit found

| Tree | Branch | HEAD | Working tree |
|---|---|---|---|
| `/home/x1bncwn/claude/nexus-agent` | `revendor-cpptui` | `89d75d2` | 127 tracked files modified, 21 untracked paths |

* 13 commits ahead of `origin/revendor-cpptui`; nothing pushed.
* The change series' five themes: the **RapidJSON migration** (jsoncpp → vendored RapidJSON),
  the **one-JSON-one-shape** redesign (native + schema carriers, one history writer),
  the **history tool removal** + the **subagent_status** addition, the **tool-loop cap** +
  **compaction span/ summary** rework, and the **UI/TUI** churn (picker activation, lane
  status, compaction banner, live reply text).
* 19 plugin binaries tracked under `tools/lib/`; 18 modified, 1 deleted
  (`libtool_history.so`), 1 **untracked** (`libtool_subagent_status.so`).

### Gate evidence

| Check | Result |
|---|---|
| Isolated configure (`tmp/audit-src/build`, Ninja, clang 19.1.7, valijson found) | OK |
| `cmake --build build --target tests` (317 targets) | **PASS** |
| `ctest --test-dir build --output-on-failure` | **79/79 PASSED**, 346.92 s (`subagent` = 274 s) |
| Gate wiring audit (`add_test` ⊆ aggregate `tests` DEPENDS) | **complete** — no "Not Run" hole |
| Repo `git status` after the audit | **unchanged** (read-only respected) |

The suite is green, but the green is **not** proof of correctness: the findings below are
exactly the class of defect a passing suite does not catch.

---

## P1 — A tool call with no `id` makes the LIVE and REPLAY histories diverge

**Where:** `src/core/assistant_reply.h:94-102`, `src/core/history_message.h:99`,
`src/core/session_projection.cpp:63-69`.

**What the code does.** `parseNativeToolCallEntry` accepts a **missing** `id`:

```cpp
std::string id;
if (entry.HasMember("id") && entry["id"].IsString()) {
  id.assign(entry["id"].GetString(), entry["id"].GetStringLength());
  ...
}
```

The live writer then ships it (`history_message.h:99`):
`msg.AddMember("tool_call_id", makeString(toolCallId, alloc), alloc);`

The replay path's pairing guard rejects an empty id (`session_projection.cpp:65`):
`if (callId.empty()) return false;` → the tool result is downgraded to `role:"user"`.

**Proven** with `/tmp/probe_parity.cpp` (compiled against the repo's own headers):

```
parseSchemaMessage(ok=1) calls=1
  id=[] name=[shell]
live  = [{"role":"assistant","content":"running it","tool_calls":[{"id":"","type":"function",
         "function":{"name":"shell","arguments":"{\"bin\":\"echo\"}"}}]},
         {"role":"tool","tool_call_id":"","content":"the result"}]
replay= [{"role":"assistant","content":"running it","tool_calls":[{"id":"","type":"function",
         "function":{"name":"shell","arguments":"{\"bin\":\"echo\"}"}}]},
         {"role":"user","content":"the result"}]
PARITY(live==replay)=0
```

**Why it matters.** The "one JSON, one shape" contract (AGENTS.md: *"the live round and the
replay projection share it, so a resumed session ships exactly the history the live session
did"*) is violated. A resumed session shows the model a **different conversation** than the
live one did — the tool result arrives as a user turn instead of an addressed tool result.
Independently, a `role:"tool"` message with `tool_call_id:""` violates the OpenAI pairing
rule (a tool message must reference a declared call id), so the live path can draw an
HTTP 400 from a real provider.

**Minimal fix.** Reject a tool call with an empty/missing `id` at the parse gate
(`assistant_reply.h`) — an id is required by the native shape — or synthesize a stable id
(e.g. `call_<index>`) in the SAME place for both carriers. Either way the live writer and
the projection must agree; the pairing guard's empty-id rejection is the correct guard and
should be the only one.

---

## P1 — The shell tool's staged kill MISSES a process that leaves the process group

**Where:** `src/tools/plugins/tool_shell.cpp:217` (`setpgid(0,0)`), `:370` and `:378`
(the kill waves).

**What the code does.** Each child makes itself a process-group leader. Both kill waves
signal **only the group**:

```cpp
for (pid_t cch : children) if (cch > 0) kill(-cch, SIGTERM);   // wave 1
for (pid_t cch : children) if (cch > 0) kill(-cch, SIGKILL);   // wave 2
```

A child that calls `setsid()`/`setpgid()` (or any daemonizing grandchild) **leaves that
group** and survives both waves. Note the contrast with the background-job path, which gets
this right (`src/tools/job_registry.cpp:659-660`): `kill(-ch, SIGKILL); kill(ch, SIGKILL);`
— **both** the group and the direct child.

**Proven** with `/tmp/probe_shell_kill.cpp`, which dlopens the **tracked**
`tools/lib/libtool_shell.so` and runs `setsid sleep 25` under
`NEXUS_TEST_SHELL_TIMEOUT_S=2`:

```
RESULT: {"exit_code":0,"stage_exit_codes":[0],"timed_out":false,"timed_out_ms":0,
         "signal":"","stdout_truncated":false,...,"markers":[]}
```

…while `ps` showed the orphan alive, reparented to init in its own session:

```
  PID  PPID  PGID   SID STAT COMMAND
 31210     1 31210 31210 S<s  sleep 25
```

**Why it matters.** The tool reported a **clean run** (`exit_code:0`, `timed_out:false`) for a
process it never killed. The timeout, the staged TERM→KILL escalation and the envelope's
first-cause fields (`timed_out`, `signal`, `markers[]`) all report the wrong thing: the
operator is told the command succeeded while it is still running. This is a security/
resource boundary, not just a reporting bug — an operator's "background" command that
daemonizes escapes teardown.

**Minimal fix.** Mirror `job_registry.cpp`'s shape: signal the direct child alongside the
group in both waves (`kill(-cch, SIGTERM); kill(cch, SIGTERM);` and likewise for KILL).
Consider making the child a **session** leader (`setsid()`) and killing the SID, which
covers a process that re-groups itself.

---

## P1 — `setModel()` holds `LlamaClient::mutex_` across a blocking catalog network fetch

**Where:** `src/core/llama_client.cpp:535-563`.

```cpp
void LlamaClient::setModel(const std::string& model) {
  std::lock_guard<std::mutex> lock(mutex_);
  ...
  const long long cat =
      resolveCatalogForModel(model, catalogProvider);  // refresh-on-miss inside
```

`resolveCatalogForModel` → `nexus::catalogResolve` → `catalogRefresh`
(`src/core/model_catalog.cpp:396-437`), which performs a `curl_easy_perform` against
models.dev (with a single-flight wait of up to 25 s for an in-flight refresh).

**Why it matters.** AGENTS.md's contract is explicit: *"curl/network calls must not be made
while holding `LlamaClient::mutex_`"*, repeated at `src/core/llama_client.h:740-741`.
`setModel` is called from the model picker's callback on the **UI thread**
(`src/main.cpp:4128`), so selecting a model that is not in the local catalog freezes the UI
for the fetch's duration **and** blocks the worker thread from taking the lock — the
in-flight turn's usage is not recorded until the fetch returns.

**Minimal fix.** Resolve the window outside the lock: snapshot `config_` under the lock,
release it, perform the catalog resolution, then re-acquire and install
`config_.maxContextTokens` (re-checking that the model has not changed). The codebase
already has the async pattern for this (`catalogRefreshAsync`, used at boot).

---

## P2 — The usage snapshot is persisted under the WRONG session, and `currentSessionId_` is raced

**Where:** `src/core/llama_client.cpp:1222`, `src/core/llama_client.h:142`.

```cpp
if (in > 0 && anchorRowId > 0 && !sessionId.empty()) {
  promptMeasurement_.sessionId = sessionId;   // the REQUEST's session ✓
  ...
}
...
persistUsageSnapshot(currentSessionId_);        // the CLIENT's session ✗
```

`noteUsage_` is called with `req.sessionIdSnap` — the session the request actually shipped
under — and uses it correctly for `promptMeasurement_`, but the **durable** write targets
`currentSessionId_`.

**The race.** `setSessionId` writes the field with **no lock**:

```cpp
void setSessionId(const std::string& sessionId) { currentSessionId_ = sessionId; }
```

It is called from the UI thread's session-switch path (`src/agent.cpp:605`, `:633`), while
the worker reads the same `std::string` at `llama_client.cpp:1171`, `:1222` and `:1863`.
A `std::string` assignment racing a read is a data race — the reader can observe a torn or
freed buffer.

**Failure scenario.** The operator switches from session A to session B while A's request is
in flight: A's usage is written into **B's** `agent_memory` KV rows, and on resume
`Agent::seedUsageFromSnapshot` shows A's occupancy in B's gauge.

**Minimal fix.** Persist under the request's session (`persistUsageSnapshot(sessionId)` — the
parameter already carries it), and guard `currentSessionId_` with `mutex_` (or make it an
atomic `shared_ptr<const std::string>`), with `setSessionId` taking the lock.

---

## P2 — The per-session usage KV rows hold CUMULATIVE client-lifetime totals

**Where:** `src/core/llama_client.cpp:1217-1218` and `:1234-1248`.

```cpp
usageTotals_.inputTokens += acct.uncachedInput;   // never reset by a session switch
usageTotals_.outputTokens += acct.out;
...
ctxManager_->setMemory(sessionId, "usage.input_tokens",
                       std::to_string(usageTotals_.inputTokens));
```

`Agent::resetContextGauge` (`src/agent.cpp:611`, `:636`) is called on a session switch, but
it clears only the *last-response* fields (`llama_client.cpp:519-533`); the cumulative
accumulators survive.

**Failure scenario.** Session A uses 100 K input tokens; the operator switches to session B;
B's first response adds 1 K, and `usage.input_tokens` for B is written as 101 K. The
per-session total is not per-session, and it is durable (it lives in SQLite).

**Minimal fix.** Either make the accumulators per-session (reset them in
`resetContextGauge`) or stop writing cumulative totals into per-session KV rows.

---

## P2 — The compaction ceiling AND the fit check both exclude the always-shipped system prefix

**Where:** `src/core/llama_client.cpp:2173-2182` (the view), `:2202-2206` (`total`),
`:2311-2316` (`tailTokens` + the fit check).

```cpp
// THE VIEW: the conversation without the system node (the stable prefix ...)
for (const auto& m : projected) {
    if (m.role == "system") continue;
```

Both `total` and `tailTokens` are computed over that view, so neither contains the system
prompt's tokens — yet `nexus::compactionCeiling(window, reserved)` is a fraction of the
**full** model window. The system prefix is real occupancy against that ceiling but is
absent from both numbers.

**Failure scenario.**
(a) *Measured path* — the trigger is right (the provider's own `prompt_tokens` does include
the system prefix and pulls `total` up via `max(estimate, occupancyFloor)`), but
`compactedShapeFits(replacementTokens, tailTokens, ceiling)` compares a shape that excludes
the system prefix against a ceiling for the full window — so it accepts a shape whose true
wire size is `replacement + tail + system`, which can exceed `window`.
(b) *Unmeasured path* (first request in a session, or right after a model/session switch —
`measuredOccupancyFloor` returns −1) — the **trigger itself** under-counts by the system
prefix's size.

**Minimal fix.** Add the system node's token estimate to the compaction base (one change at
the `view` construction plus the two arithmetic sites).

---

## P2 — The `runParallel` path can leave a status row non-terminal forever

**Where:** `src/tools/subagent.cpp:276` and `:758-766`.

`prepChildSession` releases its own guard before returning:

```cpp
// THE HAND-OFF ✓ — the child is registered and alive ✓; the caller's
// guard owns the row from here ✓.
prepGuard.release();
return child;
```

…but the caller installs its guard **after** `beginChild` has already constructed the
ToolManager, loaded the manifest and built the child's LlamaClient:

```cpp
auto client = beginChild(children[i], ...);     // line 758 — can throw
LiveChild lc;
lc.req = children[i];
lc.childSession = childSession;
lc.guard = std::make_unique<StatusGuard>(*this, childSession);   // line 766
```

If `beginChild` throws, the wave unwinds with **no guard alive** and the row stays
`"queued"` — permanently non-terminal. AGENTS.md's contract is explicit: *"A status row is
NEVER left non-terminal… A new dispatch path that drives a child MUST hold a guard."*

**Minimal fix.** Create `lc.guard` immediately after `prepChildSession` returns, **before**
`beginChild`.

---

## P2 — The MCP inbound connect blocks the startup path on the main thread

**Where:** `src/agent.cpp:274-295`.

```cpp
// MCP inbound servers (Stage 2): eager connect on THIS (main) thread,
// before the worker spawns ...
for (const auto& row : mcpClients_->connectAll(cfg_.mcpServers,
                                               tools_.get(), 5000, 60000)) {
```

`connectAll` is given a 5 000 ms per-server cap, on the main thread, **before the TUI
appears**. With several configured servers the operator stares at a blank terminal for
5 s × N. The failures are non-fatal (one row per server), but the *latency* is paid up front.

**Minimal fix.** Connect after the TUI is up (or in parallel), so a slow server delays only
its own tools' availability.

---

## P2 — The `subagent_status` plugin binary is UNTRACKED

**Where:** `tools/lib/libtool_subagent_status.so`.

```
$ git status --porcelain -- tools/lib/
 M tools/lib/libtool_ask_user.so
 ...
 D tools/lib/libtool_history.so
 M tools/lib/libtool_write_file.so
?? tools/lib/libtool_subagent_status.so
```

**Why it matters.** The tracked binaries are tracked **on purpose** (AGENTS.md: *"the
repo-root run needs them without a build step"*). A fresh clone would have the manifest
entry (`tools/tools.json` lists `subagent_status`) but **no `.so`** → `dlopen` fails →
the tool silently disappears from the model's catalog. The plugin source and the manifest
entry are in the tree; only the binary is missing.

**Minimal fix.** `git add tools/lib/libtool_subagent_status.so` alongside the 18 rebuilt
binaries.

---

## P2 — The tracked plugin binaries are STALE against the current sources

**Where:** `tools/lib/*.so` vs `src/tools/**`.

The mtimes disagree: `src/tools/job_registry.cpp` (Dec 13) is **newer** than three tracked
binaries (Dec 11):

```
$ find src/tools -name '*.cpp' -newer tools/lib/libtool_shell.so
1797187579 src/tools/job_registry.cpp
```

A separate reviewer also compared the tracked `.so` against the build tree's copies and
found every tracked binary differing byte-wise (different Build IDs; symbol counts differ
by 1 on the six holder plugins) — i.e. the tracked set was produced by a **different
compile-flag set** than the current build.

AGENTS.md's contract: *"Rebuild and commit them whenever the build flags OR the plugin
sources change — a tracked `.so` that no longer matches the sources it was built from is
dlopen'd against a host it may not match."*

**Minimal fix.** Rebuild the plugins and copy the fresh binaries in (the CMake POST_BUILD
step does this) before the commit.

---

## P3 — `config.example.json` fails its own schema validation (PRE-EXISTING, not a regression)

**Proven** with `/tmp/probe_config.cpp` (valijson + the RapidJson adapter, mirroring
`src/config.cpp::validateAgainstSchema`):

```
VALIDATION FAIL
  - 'comment_reasoning'   / <root> / [inference] / [providers] / [0]
  - 'comment_opencode'    / <root> / [inference] / [providers] / [1]
  - 'comment_opencode'    / <root> / [inference] / [providers] / [2]
  - 'comment_distill'     / <root> / [inference] / [providers] / [3]
  - 'comment_max_tool_iterations' / <root> / [inference]
```

`schemas/config.schema.json` sets `additionalProperties: false` on both `inference` and each
provider item, while the example carries `comment_*` keys inside them.

**Regression status: PRE-EXISTING.** Running the same probe against **HEAD's** schema with
the **working tree's** example produces the identical failure, and HEAD's schema was also
`additionalProperties: false` with HEAD's example carrying the same `comment_*` keys. The
**live** `config.json` PASSES (it has no `comment_*` keys). So the documented
"copy `config.example.json` → `config.json`" path fails at startup — but it failed before
this series too. Worth fixing; not a defect introduced here.

**Minimal fix.** Either allow `comment_*` keys in the schema (a `patternProperties` entry
for `^comment_`), or move the comments out of the validated objects.

---

## P3 — AGENTS.md's counts and file list have drifted

* AGENTS.md claims *"73 unit-test binaries … 74 CTest entries"*; the tree actually has
  **78** `add_executable` targets and **79** `add_test` entries (the `cpu_probe` suite
  registers twice).
* The documented `src/tui/` list omits every new header (`lane_keys.h`, `status_fit.h`,
  `think_block.h`, `transcript_layout.h`, `compaction_banner.h`, `lane_status.h`,
  `live_reply_text.h`, `picker_activation.h`) and existing ones (`lane_nav.h`,
  `viewport_geometry.h`).
* AGENTS.md says *"Esc/Ctrl+G cancel only the running turn"*; the live binding has Ctrl+G on
  `session.first` (jump to first message) — only Esc interrupts.

---

## P4 — Test coverage gaps (each with the mutation that would stay green)

* **`tests/test_tool_abi_atomic.cpp`** dlopens only `libtool_remember.so`; reverting any
  *other* holder (e.g. `tool_job_list.cpp:72` from `g_jobs.acquire()` back to a raw
  `shared_ptr`) would **not** turn it red. The `static_assert`s cover the TYPE, not which
  plugins use it.
* **`tests/test_subagent.cpp`**'s StatusGuard pin drives the **background** path only.
  Deleting `subagent.cpp:766` (the parallel wave's guard) leaves every test green — exactly
  the F-gap above.
* **`tests/test_tools.cpp`** does not pin the `markers[]` entry for the KILL branch
  (`tool_shell.cpp:653-655`); dropping that `PushBack` stays green.
* **`tests/test_tool_output.cpp`** never exercises the *nested* (non-top-level) binary
  scrub (`src/core/tool_output.h:301-326`) nor the unlimited escape hatch (`:338-339`).
* **No test** pins the context gauge's replace-vs-max semantics or the session-scoped usage
  persistence (F2/F3 above).
* **`tests/test_picker_activation.cpp`** links `src/tui/picker_activation.h` plus a local
  `ProbePicker` stand-in — it never includes `src/main.cpp`, so dropping `armGhostEnter()` at
  `main.cpp:4768`/`:4813` would not turn it red.

---

## Verified CORRECT (checked and ruled out)

* **The ghost-Enter fix is real.** The vendored fork dispatches registered keys (consume=false)
  → the focused widget → the dialogs last, and `Button::on_event` consumes the activate key.
  The gate now lives entirely in the shared `PickerActivation::wrap` (used by both the
  `actions` vector and the Button's `on_click`), and `routeEnter` / `PickerDialog::on_event`
  no longer duplicate the check. The ghost is armed only at `/sessions` and `/theme` — not
  for the DOWN-arrow subagent picker or the async `/models` path.
* **The MCP serve surface is correct**: `defaultExpose` = **14** tools including `remember`,
  with no `history`, no `subagent_status`; the config list replaces the default; unloadable
  tools are dropped.
* **The `history` removal is complete in the code paths**: plugin source, tracked binary,
  manifest entry, CMake target, MCP serve entry, child-tools.json. Only two stale *document*
  references remain (`docs/NEXUS-AGENT-ANALYSIS.md:109`, `.remember/remember.md:23`).
* **All 8 plugin holders were converted to `PluginOwner<T>`** (no raw `shared_ptr` global
  remains in any of the 19 plugin sources); `PluginOwner` has **no** `operator->`, so the
  use-after-free trap does not compile.
* **The RapidJSON migration is clean**: one parse policy
  (`kParseStopWhenDoneFlag | kParseIterativeFlag`) — no other `Parse<>` call site in `src/`;
  `parseJsonObject` is the typed gate; no jsoncpp remains (only a comment).
* **The control-byte repair is correctly scoped**: it touches only bytes illegal inside a
  string VALUE, preserves existing escapes, is single-pass O(n), and is applied at **both**
  argument-parse sites (`assistant_reply.h:121`, `tool_call_parse.h:122`). Genuinely
  malformed payloads (missing value / stray brace / truncated string / non-object) are still
  rejected.
* **The tool-path invariant holds**: `dlopen` is the only compiled-tool path;
  `registerVirtualTool` is the only host-side path.
* **The `pattern`-stripping in `tool_validator.cpp:171-178`** strips only the `pattern`
  keyword **on the property** (not the schema, not the whole property) — the previously-fixed
  bug is still fixed.
* **The gauge's replace-vs-max semantics are right**: `lastContextTokens` is replaced, never
  maxed; the reasoning term is added only when `total_tokens == prompt + completion + reasoning`;
  shape changes clear it; a compaction does not rewrite it.
* **The context-window precedence is right**: provider-pool floor → explicit
  `inference.max_context_tokens` → catalog → 0 (unresolved, with a loud warning). No
  hardcoded model roster.
* **The BuildingBody wake-source guard is complete**: the wait budget is forced to 0 whenever
  a request is parked at `BuildingBody`, and all six park sites are inside the guarded loop.
* **The tool-loop cap's final step is a graceful stop** (no tools catalog, no `tool_choice`,
  a transient `MAX_STEPS_PROMPT`), not a hard error.
* **`NDEBUG` is scoped to the runtime targets** — the assert-based tests keep their
  assertions; the `-UNDEBUG` fix from the earlier audit is in place.
* **The prompts teach the same native assistant-message shape** as the schema carrier, and
  the channel rule (reply channel vs machine parameters) matches AGENTS.md.

---

## Recommendations, in order

| # | Action | Severity | Effort |
|---|---|---|---|
| 1 | Reject (or synthesize) a missing tool-call `id` in `assistant_reply.h` so the live and replay histories stay byte-identical | P1 | small |
| 2 | Signal the direct child alongside the process group in `tool_shell.cpp`'s two kill waves (mirror `job_registry.cpp:659-660`) | P1 | small |
| 3 | Move the catalog resolution out of `LlamaClient::mutex_` in `setModel` (or make it async) | P1 | small |
| 4 | Persist the usage snapshot under the request's session; lock `currentSessionId_` | P2 | small |
| 5 | Make the cumulative usage accumulators per-session (or stop writing them to per-session KV) | P2 | small |
| 6 | Include the system prefix in the compaction ceiling and the fit check | P2 | medium |
| 7 | Install the parallel wave's `StatusGuard` before `beginChild` | P2 | small |
| 8 | Move the MCP inbound connect off the startup-blocking path | P2 | medium |
| 9 | `git add tools/lib/libtool_subagent_status.so` + rebuild the 18 stale plugin binaries before committing | P2 | small |
| 10 | Fix the `comment_*` keys vs `additionalProperties: false` (example ↔ schema) | P3 | minutes |
| 11 | Refresh AGENTS.md's test counts, the `src/tui/` file list, and the Esc/Ctrl+G sentence | P3 | minutes |
| 12 | Add the missing pins: the gauge's replace-vs-max + session-scoped persistence; the parallel-wave StatusGuard; the other 7 plugin holders; the shell `markers[]` KILL branch | P4 | medium |

**Not performed (read-only audit):** no source change, no git mutation, no in-repo build,
no DB write. No commit is implied by this document.

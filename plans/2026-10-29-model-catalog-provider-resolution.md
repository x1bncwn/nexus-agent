# Provider-Aware Model Catalog Resolution Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the context-window gauge resolve for models that exist in models.dev but are missing from a fresh on-disk cache, and resolve the window from the *configured provider's* catalog entry instead of an arbitrary provider with the same model id.

**Architecture:** Preserve provider identity in the catalog (provider → model → context) in both the v2 cache file and memory; link a configured provider to the catalog by provider id (explicit `catalog_provider`, else the provider's `name`); never match by URL. Lookup order: provider-scoped exact → provider-scoped sparse-key tail match → global exact **only when unambiguous** → 0 (nexus never guesses a window). Refresh the catalog once per process on a lookup miss regardless of cache age (the reported bug: a 5-day-old cache that lacks a newly released id was never refreshed because only 7-day staleness triggered a fetch).

**Tech Stack:** C++17, jsoncpp, libcurl, SQLite-backed cache file beside the DB (`<dbPath>.models.json`), CMake/CTest, plain-`main` unit tests.

**Spec:** `plans/reference-notes/opencode.md` § "Model catalog & provider identity (2026-10-29 research)" (the subagent's opencode study, condensed with file:line references) + operator directive 2026-10-28: "match the provider's context length, not a random one; no model-specific code; no URL matching."

## Global Constraints

- C++17, 2-space indent, `NEXUS_*` include guards, Google-ish naming; Doxygen `///` / `/** */` for interface docs, no banner comments.
- Never hardcode a per-model context table; a model the catalog does not know stays **0 = unresolved** (loud warning). Do NOT port opencode's 200k/32k fallback.
- Provider → catalog linkage is by id only. Never by `api_url`, never by model-name heuristics alone.
- Build gate before every commit: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` (all green).
- Do not pipe build output into `head` (SIGPIPE kills the build).
- Do not touch `nexus-agent.db`; tests use `/tmp` files only. Commits are deferred to the operator approval gate.
- Keep the existing public policy comments truthful (update them with the code).

## Review Focus

1. **Fresh-but-outdated cache + unknown model** — must refresh once and resolve (this is the reported `minimax-m3.1-flash` / `deepseek-v4.1-flash` bug). Test: `catalogResolve` miss → refresh invoked once → value returned.
2. **Same model id under many providers with different windows** — provider-scoped lookup must return that provider's value; a global lookup must return 0, never a random provider's window. Test: two-provider fixture with divergent values.
3. **Legacy v1 cache after upgrade** — must keep resolving via the global stage and be rewritten as v2 on the next refresh. Test: load v1 shape, assert global exact lookup, then refresh and assert the file is v2.
4. **Config with no catalog id** — ambiguous global ids resolve to 0 with a WARN, never a guess. Test: global lookup on the divergent fixture returns 0.
5. **Offline / first run / failed fetch** — lookups return 0, no crash, in-memory catalog not clobbered. Test: bad `file://` refresh keeps prior entries (existing assertion).
6. **Explicit `inference.max_context_tokens`** — still wins over catalog values at both startup and `setModel`. Verified live in Task 4.

---

### Task 1: Provider-aware catalog store

**Files:**
- Modify: `src/core/model_catalog.h` (API + policy comment)
- Modify: `src/core/model_catalog.cpp` (cache v2, lookup chain, ambiguity rule)
- Modify: `plans/reference-notes/opencode.md` (already appended — verify present, keep current)
- Test: `tests/test_model_catalog.cpp`

**Interfaces:**
- Consumes: existing `catalogLoad(path)`, `catalogRefresh(path, err, urlOverride)`, `catalogIsStale()`.
- Produces:
  - `long long nexus::catalogContextLength(const std::string& modelId, const std::string& catalogProvider = "");`
  - cache v2 JSON written by `catalogRefresh`, read by `catalogLoad`:
    `{"version":2,"fetched_at":<epoch-s>,"providers":{"<providerId>":{"models":{"<modelId>":{"context":<n>}}}}}`
    (provider and model ids stored downcased).
  - v1 compatibility: root `"models": { "<id>": <n> }` loads into provider key `""` (global-only, no provider identity).

- [ ] **Step 1: Write the failing tests** in `tests/test_model_catalog.cpp`. Keep the existing sections; add a v2 section before the refresh section:

```cpp
// --- 1b. v2 cache: provider identity preserved -------------------------
const std::string v2 = tmpPath("catalog-v2");
{
  std::ofstream f(v2);
  f << R"({"version": 2, "fetched_at": 1, "providers": {
      "nvidia": {"models": {
        "minimaxai/minimax-m3.1-flash": {"context": 262144},
        "deepseek-ai/deepseek-v4.1-flash": {"context": 1000000},
        "shared/model-a": {"context": 32000}
      }},
      "openrouter": {"models": {
        "minimaxai/minimax-m3.1-flash": {"context": 1048576},
        "shared/model-a": {"context": 32000}
      }}
    }})";
}
catalogLoad(v2);
CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "nvidia") == 262144);
CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "openrouter") == 1048576);
CHECK(catalogContextLength("MINIMAXAI/MINIMAX-M3.1-FLASH", "NVIDIA") == 262144);
CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash") == 0);   // ambiguous → never guess
CHECK(catalogContextLength("shared/model-a") == 32000);             // providers agree
CHECK(catalogContextLength("deepseek-ai/deepseek-v4.1-flash-1017", "nvidia") == 1000000);
CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "unknown-provider") == 0);
```

Also add: a v1-cache section (`catalogLoad` a legacy `{"fetched_at":N,"models":{...}}` file → global exact resolves; provider-scoped still resolves through the global stage), and extend the refresh fixture to two providers that define the same model id with different contexts, asserting provider-scoped values and global 0 after `catalogRefresh` + `catalogLoad`.

- [ ] **Step 2: Run the tests to verify they fail**

Run: `cmake --build build --target test_model_catalog && ./build/tests/test_model_catalog`
Expected: compile failure on the two-argument `catalogContextLength` (or failed provider assertions).

- [ ] **Step 3: Implement the store in `src/core/model_catalog.cpp`**

- Replace `gCatalog` with `std::unordered_map<std::string, std::unordered_map<std::string, long long>> gProviders;` (provider → model → context). Keep it under the existing `gMu`.
- `catalogLoad`: parse `"version"`; `>= 2` → walk `providers/<p>/models/<m>/context`; otherwise if root `"models"` is an object of numbers → walk into `gProviders[""]`. Downcase both ids; skip non-positive contexts. Set `gFetchedAt`.
- `catalogRefresh`: build the same nested map from the models.dev wire shape (`<provider>/models/<id>/limit/context`); serialize it as v2 in `writeCache` (`version: 2`, nested `providers`); reject an empty map as today. Keep the file:// seam and the "failed refresh keeps in-memory data" behavior.
- `catalogContextLength(modelId, catalogProvider)`:
  1. provider-scoped exact (skip when `catalogProvider` empty);
  2. provider-scoped tail match (existing longest-tail rule, inside that provider only);
  3. global exact across all providers: one distinct value → return it; conflicting values → `Logger::log(..., WARN, "catalog")` naming the values/providers and return 0;
  4. global tail match with the same agreement rule (max tail length, then distinct values);
  5. 0.
  Keep the existing tail helper and case folding. Update the header comment to state this order and the ambiguity rule.

- [ ] **Step 4: Run the tests to verify they pass**

Run: `cmake --build build --target test_model_catalog && ./build/tests/test_model_catalog`
Expected: `PASS: test_model_catalog`.

- [ ] **Step 5: Commit (operator approval gate)**

```bash
git add src/core/model_catalog.h src/core/model_catalog.cpp tests/test_model_catalog.cpp plans/reference-notes/opencode.md
git commit -m "feat(catalog): preserve provider identity; ambiguity-safe lookup"
```

---

### Task 2: Refresh-on-miss policy + engine plumbing

**Files:**
- Modify: `src/core/model_catalog.h` / `src/core/model_catalog.cpp` (add `catalogResolve`)
- Modify: `src/core/llama_client.cpp:196-215` (resolve helper), `:639-661` (init), `:921-943` (`setModel`)
- Test: `tests/test_model_catalog.cpp`

**Interfaces:**
- Consumes: Task 1's `catalogContextLength(modelId, catalogProvider)`, `catalogRefresh`.
- Produces: `long long nexus::catalogResolve(const std::string& modelId, const std::string& catalogProvider, const std::function<bool()>& refreshFn);` — lookup; on 0, run `refreshFn()` at most **once per process** (thread-safe `std::atomic<bool>`), retry the lookup, return the result.
- Produces (llama_client, file-static): `std::string catalogProviderFor(const nexus::LlamaConfig& cfg)` — first non-empty `providers[i].catalogProvider`, else first non-empty `providers[i].name`, else `""`.

- [ ] **Step 1: Write the failing test** in `tests/test_model_catalog.cpp` (place it immediately after the v2 section so it is the first `catalogResolve` call in the process):

```cpp
// Miss → refresh ONCE per process, then retry.
int calls = 0;
auto refresh = [&]() {
  ++calls;
  std::string e;
  return catalogRefresh(v2, &e, "file://" + v2Fixture);
};
CHECK(catalogResolve("late/model-x", "nvidia", refresh) == 777777);
CHECK(calls == 1);
CHECK(catalogResolve("still/missing", "nvidia", refresh) == 0);
CHECK(calls == 1);
```

Create `v2Fixture` in this step as a models.dev **wire**-shaped file (the
`catalogRefresh` input), not a cache file:
`{"nvidia":{"models":{"late/model-x":{"limit":{"context":777777}}}}}`.

- [ ] **Step 2: Run to verify it fails**

Run: `cmake --build build --target test_model_catalog && ./build/tests/test_model_catalog`
Expected: compile failure (`catalogResolve` undeclared).

- [ ] **Step 3: Implement**

- `model_catalog.cpp`: a file-static `std::atomic<bool> gMissRefreshDone{false};` and `catalogResolve` as specified. Document the exact contract in the header (Doxygen) and note that it replaces the old stale-gated miss path.
- `llama_client.cpp`:
  - Rewrite the `resolveCatalogForModel` comment + body to delegate to `nexus::catalogResolve`, passing a lambda that calls `catalogRefresh("", &err)` and logs failures with the existing `"[catalog] refresh failed: "` wording.
  - Add `catalogProviderFor` and pass the provider id at both resolution sites; include `provider=` in the existing `[catalog]` log lines when it is non-empty.
  - Keep `agent.cpp`'s startup staleness refresh unchanged.

- [ ] **Step 4: Run to verify it passes**

Run: `cmake --build build --target test_model_catalog && ./build/tests/test_model_catalog`
Expected: `PASS: test_model_catalog`.

- [ ] **Step 5: Commit (operator approval gate)**

```bash
git add src/core/model_catalog.h src/core/model_catalog.cpp src/core/llama_client.cpp tests/test_model_catalog.cpp
git commit -m "fix(catalog): refresh once on miss regardless of cache age"
```

---

### Task 3: Config surface for the catalog provider id

**Files:**
- Modify: `src/core/provider.h` (add `std::string catalogProvider;`)
- Modify: `src/core/llama_client.h` (LlamaConfig: same field, top-level default)
- Modify: `src/config.cpp:42-118` (`applyProviderBlock`), `:120-190` (top-level parse)
- Modify: `schemas/config.schema.json` (top-level `inference` properties **and** `providers.items.properties`)
- Modify: `config.example.json` (top-level `inference`)
- Modify: `config.json` (top-level `inference` only — no secrets)

**Interfaces:**
- Consumes: Task 2's `catalogProviderFor`.
- Produces: config key `catalog_provider` (string) at both the `inference` top level (rotation-wide default, inherited like `reasoning_effort`) and inside each provider block (override). Semantics documented in `provider.h`: the models.dev provider id whose catalog entry this endpoint serves; empty = fall back to `name`, then to the global ambiguity-safe lookup.

- [ ] **Step 1: Add the fields and parsing**

`provider.h` (next to `model`):
```cpp
/// models.dev provider id this endpoint serves (e.g. "nvidia"). Empty =
/// fall back to `name`, then to the global ambiguity-safe catalog lookup.
/// Used ONLY for catalog resolution — never for request routing.
std::string catalogProvider;
```
`llama_client.h` (LlamaConfig, near `model`): same field with a comment that it is the top-level default inherited by provider blocks.
`config.cpp`:
- top level: `cfg.catalogProvider = inf.get("catalog_provider", cfg.catalogProvider).asString();`
- `applyProviderBlock`: `prov.catalogProvider = p.get("catalog_provider", tld.catalogProvider).asString();`
`schemas/config.schema.json`: add `"catalog_provider": { "type": "string" }` to both provider-item properties and the top-level inference properties.

- [ ] **Step 2: Populate the live config**

- `config.json`: add `"catalog_provider": "nvidia",` to the top-level `"inference"` object (all four `nim-pool-*` endpoints serve NIM).
- `config.example.json`: add the same key with a short Doxygen-free comment? JSON has no comments — just the key.

- [ ] **Step 3: Verify the parse end-to-end**

Run: `cmake --build build`, then launch `./build/nexus-agent --session cat-check` under `tmux` for a few seconds (startup resolution needs no API call) and inspect the per-run log in the working directory:
`[catalog] provider=nvidia model=minimaxai/minimax-m3.1-flash → context=262144`.
Expected: the provider is present in the log line; a schema/parse error fails `loadConfig` loudly.

- [ ] **Step 4: Commit (operator approval gate)**

```bash
git add src/core/provider.h src/core/llama_client.h src/config.cpp schemas/config.schema.json config.example.json config.json
git commit -m "feat(config): catalog_provider links an endpoint to its models.dev entry"
```

---

### Task 4: Live verification and ledger

**Files:**
- Modify: `.superpowers/sdd/2026-10-29-model-catalog-provider-resolution/progress.md` (create if absent)

- [ ] **Step 1: Clean gate**

Run: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
Expected: every test passes (26+ suites), no compile warnings introduced.

- [ ] **Step 2: Live gauge check** (offline-safe: startup resolution needs no API call)

Under `tmux`, run `./build/nexus-agent` with the operator config:
1. startup model `minimaxai/minimax-m3.1-flash` → status-bar gauge shows `.../262144`;
2. open the model picker (ctrl+p → models) and switch to `deepseek-ai/deepseek-v4.1-flash` → gauge shows `.../1000000`;
3. `grep -o '"version": *2' nexus-agent.db.models.json` → matches (the on-miss refresh rewrote the v1 cache as v2).

Expected: no `?` gauge for either model; log lines name `provider=nvidia`.

- [ ] **Step 3: Record the outcome**

Write the ledger (goal, decisions: no 200k fallback, legacy v1 → provider `""`, one-shot miss refresh; verified outputs; any deviations). Do not commit unless the operator approves.

---

## Self-Review Notes

- Determinism: every tail/global ambiguity either resolves to one distinct value or 0 with a WARN — no iteration-order dependence.
- No model names appear in code or tests except as fixture data.
- `catalogContextLength`'s old single-argument callers remain source-compatible via the default argument.
- The 7-day startup refresh in `agent.cpp` stays; the miss refresh is additive and bounded to one network attempt per process.
- Deliberate divergence from opencode: unknown stays 0 instead of 200k/32k. Recorded in the reference note and the ledger.

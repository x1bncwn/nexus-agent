# Configuration-Interface Pass Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The model picker stops clobbering role-reserved models, the picker's choice persists across restarts via an atomic-swap config writer, per-role models become declarable, and `/config` becomes a schema-driven browser + editor for the whole configuration surface.

**Architecture:** A new `config_writer` module owns every UI-driven `config.json` write (parse → patch owned keys → atomic rename, transient `.bak` restored on failure). The engine's `setModel` becomes pool-scoped (general pool only) with the context-window floor scoped to the general pool. The picker gains role awareness + a labeled source; `/config` renders the editable surface from `schemas/config.schema.json` with staged edits, a validation gate, and save through the writer.

**Tech Stack:** C++17, CMake, RapidJSON (the only JSON library), valijson (schema validation, `HAVE_VALIJSON`), the vendored nexustui TUI.

**Spec:** `plans/2026-12-22-config-interface-pass-design.md` (the approved design; the plan argues from it).

## Global Constraints

- **TDD for every fix**: the RED pin observed failing before the implementation, GREEN after.
- **Clean build + ALL tests green before EVERY commit** (the repo's hard rule): `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` — all pass or the commit does not happen.
- **RapidJSON only** (`third_party/rapidjson/`, `RAPIDJSON_HAS_STDSTRING=1`); every structured payload parses through `parseJsonObject()`; guard every member read.
- **Never commit API keys**: `config.json`/`config.local.json`/DBs are gitignored; `config.example.json` stays key-free (`nvapi-YOUR_KEY_HERE` placeholders).
- **The config file carries live keys**: the writer preserves every member (values + order); the temp files (`config.json.bak`, `config.json.new`) are gitignored.
- **Structural checks only** — no string-matching diagnostics on wire text.
- **Never modify production DB rows** (`nexus-agent.db`) — read-only queries only.
- Tests are offline (loopback fake servers on 127.0.0.1 only), plain `main()` + asserts, wired into `tests/CMakeLists.txt` (target + the `tests` DEPENDS custom target — a test only `add_test`-ed reports "Not Run").
- The tracked plugin binaries (`tools/lib/libtool_*.so`) are rebuilt in step whenever plugin sources change (none of these tasks touch a plugin — verify 19/19 identical at the end).

## Review Focus

The failure modes the spec implies but no single task's happy-path test exercises — each pinned by the named test in the owning task:

1. A UI write corrupting the live keys in `config.json` → `test_config_writer.cpp`'s key-preservation pin (a file carrying live-shaped keys loses nothing through a patch).
2. A torn `config.json` on a crash mid-write → `test_config_writer.cpp`'s atomicity pin (the old file survives a failed write; the rename is the only commit point).
3. A pick that *looks* persisted but silently reverts (an explicit general-pool `model` shadows `inference.model`) → `test_config_writer.cpp` + `test_set_model_scope.cpp`'s shadow pin.
4. A role-reserved model clobbered by a chat pick → `test_set_model_scope.cpp`'s clobber-regression pin.
5. The compaction trigger shifting unexpectedly (the window-floor scoping) → `test_set_model_scope.cpp`'s floor pin + the flagged consequence in the spec.
6. A leftover `config.json.bak` carrying live keys → the `.gitignore` pin in Task 1.
7. The `.local.json` overlay silently hiding UI writes (shallow per-top-level merge) → `test_config_role_models.cpp`'s overlay-shadow WARN pin.
8. The picker fetching a role-reserved provider's model list → `test_set_model_scope.cpp`'s list-source pin.

---

### Task 1: The config writer (atomic swap + transient backup)

**Files:**
- Create: `src/core/config_writer.h`, `src/core/config_writer.cpp`
- Test: `tests/test_config_writer.cpp`
- Modify: `tests/CMakeLists.txt`, `.gitignore`

**Interfaces:**
- Produces (later tasks rely on these exact names):
  ```cpp
  namespace nexus {
  /// One owned-key patch: the key path inside the config object (each
  /// element a member name; an empty path = the root) + the value to set.
  /// An empty rapidjson::Value of type kNullType with `remove=true` REMOVES
  /// the key (the persistence-shadow fix clears general-pool `model` keys).
  struct ConfigPatch {
    std::vector<std::string> path;
    rapidjson::Value value;   // moved in
    bool remove = false;
  };
  /// Writes `patches` into the JSON file at `path`: read → backup
  /// (`path + ".bak"`) → parse → apply → serialize (PrettyWriter, 2-space)
  /// → `path + ".new"` → fsync → rename over `path` → delete the `.bak`.
  /// ANY failure restores `path` from the backup and returns false.
  /// The caller's `path` must exist (a missing file is an error, never a
  /// create). UI-thread-only (the single writer).
  bool saveConfigKeys(const std::string& path,
                      std::vector<ConfigPatch> patches, std::string& err);
  }
  ```

- [ ] **Step 1: Write the failing test** (`tests/test_config_writer.cpp`)

Tests (plain `main()` + asserts, the repo's style):
- `test_preserves_every_member`: a config-shaped file with nested objects, arrays, unknown keys + live-shaped key values (`"api_key": "nvapi-XXXX"`) — patch one nested key; assert every other member/value/order survives (re-parse + walk).
- `test_key_order_preserved`: RapidJSON PrettyWriter preserves member order — assert the patched file's key order matches the original except at the patched position.
- `test_atomicity_failed_write_restores`: make the write fail (e.g. a read-only `.new` target or a patch that fails to apply); assert `path`'s content is byte-identical to the original and `.bak` is gone.
- `test_rename_is_the_commit_point`: a successful write leaves no `.new`/`.bak`; the file's content is the patched JSON.
- `test_remove_patch`: `remove=true` on an existing key deletes it; on a missing key it's a no-op success.
- `test_missing_file_is_an_error`: `saveConfigKeys` on a nonexistent path returns false with a non-empty `err`.

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_config_writer && ./build/tests/test_config_writer`
Expected: compile failure (`config_writer.h` does not exist) — the RED.

- [ ] **Step 3: Implement `src/core/config_writer.{h,cpp}`**

The module per the Interfaces block: `readJsonFile`-style read (reuse `config.cpp`'s helpers or `nexus::parseJsonObject`), the backup copy, the patch application (walk the path; `remove` deletes via `EraseMember`), PrettyWriter serialization (2-space), the `.new` write + `fsync` (via `FILE*`/`fileno` + `::fsync`), `::rename`, the `.bak` cleanup, and the restore-on-failure path. Errors into `err` (the caller logs loudly).

- [ ] **Step 4: Run the test to verify it passes**

Run: `./build/tests/test_config_writer`
Expected: all tests pass.

- [ ] **Step 5: Wire + gitignore + gate + commit**

Wire the target into `tests/CMakeLists.txt` (executable + the `tests` DEPENDS list + `add_test(NAME config_writer …)`). Add `config.json.bak` + `config.json.new` to `.gitignore`. Run the full clean gate; commit when green: `git add -A && git commit -m "config: the atomic-swap writer — parse-patch-serialize preserving every member, transient .bak restored on failure (Task 1 of the config-interface pass)"`.

---

### Task 2: `role_models` + the loader warns

**Files:**
- Modify: `src/config.h` (the `Config`/`LlamaConfig` field), `src/config.cpp` (the load + the warns), `schemas/config.schema.json`, `config.example.json`
- Test: `tests/test_config_role_models.cpp`

**Interfaces:**
- Consumes: Task 1's `saveConfigKeys` (the role pick writes `inference.role_models.<role>`).
- Produces: `LlamaConfig::roleModels` (`std::map<std::string, std::string>` — role tag → model) populated at load; `applyProviderBlock` applies a role's default to a role-reserved provider that declares NO explicit `model` (an explicit `providers[].model` still wins).

- [ ] **Step 1: Write the failing test** (`tests/test_config_role_models.cpp`)

- `test_role_models_load`: a config with `inference.role_models: {"distill": "m-distill"}` + a distill provider WITHOUT an explicit model → the provider's effective model is `m-distill`.
- `test_explicit_model_wins`: the same provider WITH an explicit `model` → the explicit model wins (the role default does not override an explicit choice).
- `test_overlay_shadow_warns`: an overlay carrying an `inference` block that shadows `role_models`/`model` → the load logs a WARN naming the shadowed owned key (capture via the Logger or a test seam).
- `test_missing_api_url_warns` (the audit's L3): a provider block lacking `api_url` → a WARN at load.

- [ ] **Step 2: Run to verify it fails** → expected: the field/warns do not exist.

- [ ] **Step 3: Implement** — the `role_models` member + its parse (an object of string→string); the `applyProviderBlock` application (a reserved role with no explicit model takes the role default); the L3 warn (a provider block without `api_url`); the overlay-shadow warn (the merge is shallow per top-level member — when the overlay's `inference` block lacks a key the baseline UI wrote, WARN). Schema + example: document `role_models` + the example provider shapes.

- [ ] **Step 4: Run to verify it passes.**

- [ ] **Step 5: Wire + gate + commit** (`config: role_models — declarable per-role models; the L3 + overlay-shadow warns (Task 2)`).

---

### Task 3: The `setModel` pool-scope + the window floor

**Files:**
- Modify: `src/core/llama_client.cpp` (`setModel`, both `resolveContextWindow` call sites ~`:446`/`:597`), `src/core/llama_client.h` if a seam is needed
- Test: `tests/test_set_model_scope.cpp`

**Interfaces:**
- Consumes: `nexus::generalProviderPool` / `nexus::roleProviderPool` (`src/core/provider_pool.h`).
- Produces: `LlamaClient::setModel(model)` updates ONLY the general-pool providers' `model` (+ the flat `config_.model`); the context-window floor resolves over the GENERAL pool only. No new public signature (the picker calls the same `setModel`).

- [ ] **Step 1: Write the failing test** (`tests/test_set_model_scope.cpp`)

- `test_chat_pick_leaves_reserved_models_alone`: a config with a chat provider + a distill provider (explicit model); `setModel("chat-model")` → the chat provider's model is `chat-model`; the distill provider's model is UNCHANGED.
- `test_flat_model_is_the_chat_model`: `config_.model` == the picked model.
- `test_window_floor_general_only`: a distill provider declaring `max_context_tokens` SMALLER than the chat providers' → the resolved chat window is NOT floored by it (the general-pool floor).
- `test_list_source_general_head` (the picker's source): `listModels`'s endpoint is the GENERAL-pool head (not `providers[0]` when that is reserved) — via the provider the fetch targets (a test seam: the fetch's URL).

- [ ] **Step 2: Run to verify it fails** → expected: the clobber + the full-list floor.

- [ ] **Step 3: Implement** — `setModel` iterates `generalProviderPool(config_.providers)` for the model update (the reserved providers untouched); both `resolveContextWindow` sites pass the general pool; `listModels`'s endpoint = the general-pool head.

- [ ] **Step 4: Run to verify it passes.**

- [ ] **Step 5: Wire + gate + commit** (`config: setModel is pool-scoped — the picker no longer clobbers role-reserved models; the window floor is general-only (Task 3)`).

---

### Task 4: The persistence-shadow fix

**Files:**
- Modify: `src/main.cpp` (the picker's pick path), `src/agent.cpp`/`src/agent.h` if the pick needs a writer hop
- Test: `tests/test_config_writer.cpp` (extend) or `tests/test_set_model_scope.cpp` (extend)

**Interfaces:**
- Consumes: Task 1's `saveConfigKeys` (the `remove` patches), Task 3's `setModel`.
- Produces: a chat pick persists as: `inference.model` = the pick + `remove` patches clearing EVERY general-pool provider's explicit `model` key.

- [ ] **Step 1: Write the failing test** — a pick followed by a simulated restart (re-load the written file) → the chat providers' effective models == the picked model (no explicit-model shadow); a reserved provider's explicit model survives the round-trip.

- [ ] **Step 2: Run to verify it fails** → expected: the shadow (the reload reverts).

- [ ] **Step 3: Implement** — the pick path builds the patch list (the flat model + the general-pool `model` removals — the writer's owned surface per the spec) and calls `saveConfigKeys`; the failure path logs loudly (the operator must never see a silent config loss).

- [ ] **Step 4: Run to verify it passes.**

- [ ] **Step 5: Gate + commit** (`config: a pick actually persists — the general-pool explicit models are cleared through the writer (Task 4)`).

---

### Task 5: The picker — role awareness, labeled source, manual entry

**Files:**
- Modify: `src/main.cpp` (the `ModelsFetched` dialog + the `/model` command), `src/core/llama_client.cpp` (`listModels`'s labeling)
- Test: `tests/test_picker_roles.cpp` (a pure seam for the role-state rendering)

**Interfaces:**
- Consumes: Task 3's `listModels` retarget, Task 4's persistence.
- Produces: the picker shows the current model PER ROLE (chat + each reserved role in the config) + the source label ("models from <provider>"); a role pick writes `inference.role_models.<role>` through the writer; a role pick accepts a manual/text entry; the chat pick keeps the immediate-save behavior.

- [ ] **Step 1: Write the failing test** — the pure seam: given a config (chat + one reserved role) + a picked model, the role-state list renders one row per role with the current model; a role pick produces the `role_models.<role>` patch list; a manual entry validates as a non-empty model id.

- [ ] **Step 2: Run to verify it fails.**

- [ ] **Step 3: Implement** — the seam in `src/tui/picker_roles.h` (pure: the role-state rendering + the patch-list construction); the `main.cpp` wiring (the dialog's rows + the role selector + the manual-entry Input + the save through the writer).

- [ ] **Step 4: Run to verify it passes.**

- [ ] **Step 5: Gate + commit** (`config: the picker is role-aware — per-role display, labeled source, manual role entry, persisted picks (Task 5)`).

---

### Task 6: The config browser seam (schema-driven)

**Files:**
- Create: `src/tui/config_browser.h` (pure seam)
- Test: `tests/test_config_browser.cpp`

**Interfaces:**
- Produces: the schema-driven section model — given a schema + a config, the browser's rows (section, knob path, current value, type, editable flag, secret flag); the staged-edit store (apply/undo/serialize to the `ConfigPatch` list); the secret-masking rule.

- [ ] **Step 1: Write the failing test** — a schema-shaped document renders rows for every leaf knob (the schema is the single source — a NEW schema knob appears as a row automatically); a staged edit produces the right `ConfigPatch` path; a secret value (a `api_key`-shaped path) is masked in the display but carries the real value for save; undo removes the staged edit.

- [ ] **Step 2: Run to verify it fails.**

- [ ] **Step 3: Implement** the pure seam (no TUI dependencies — the repo's header-only pure-seam pattern).

- [ ] **Step 4: Run to verify it passes.**

- [ ] **Step 5: Gate + commit** (`config: the schema-driven config-browser seam — rows from the schema, staged edits, secret masking (Task 6)`).

---

### Task 7: The config UI wiring (`/config`)

**Files:**
- Modify: `src/main.cpp` (the `/config` command + the dialog wiring)
- Test: live-test per the repo's rule (the TUI composition is eyeballed under tmux with the fake server); the seam is pinned by Task 6.

**Interfaces:**
- Consumes: Task 6's seam, Task 1's writer, the schema-validation path (`validateAgainstSchema` in `config.cpp`).

- [ ] **Step 1: Implement** — the `/config` command opens the browser (the sections from the seam); selecting a row opens the editor (PickerDialog for enums/booleans, the inline Input for numbers/strings); edits stage in memory; `/config save` validates the staged config against the schema (a failed validation names the offending knob and blocks the save) then writes through `saveConfigKeys`; secret editing requires an explicit confirmation; the per-role model picker (Task 5) lives inside this browser.

- [ ] **Step 2: Live-test** (the repo's rule for `src/main.cpp` UI composition): run the app against the fake server under tmux, drive `/config` (browse, edit, stage, save, validation-fail), capture the pane, eyeball BEFORE commit.

- [ ] **Step 3: Gate + commit** (`config: /config — the schema-driven browser + editor with staged edits, validation gate, and writer save (Task 7)`).

---

### Task 8: Integration, docs, final gate

**Files:**
- Modify: `AGENTS.md`, `schemas/config.schema.json` (final), `config.example.json` (final)
- Test: the full suite.

- [ ] **Step 1: Docs** — AGENTS.md: the writer's contract (the atomic swap, the owned surface, the `.bak`/`.new` gitignore), `role_models`, the pool-scoped `setModel`, the `/config` UI. Schema + example: final shapes.

- [ ] **Step 2: Plugin check** — `for f in tools/lib/libtool_*.so; do cmp "$f" "build/tools/lib/$(basename $f)"; done` → 19/19 identical (no plugin source changed; if any differ, rebuild + commit in step).

- [ ] **Step 3: Full clean gate** — `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` → all green.

- [ ] **Step 4: Commit** (`config: the config-interface pass — docs + the final gate (Task 8)`).

---

## Self-review notes (run against the spec)

- Spec coverage: G1 (Tasks 3-5), G2 (Tasks 1,4), G3 (Tasks 2,5), G4 (Tasks 2,5,6,7), the writer mechanism (Task 1), the full config UI (Tasks 6-7), the other issues (Tasks 2,7). No gaps.
- The compaction-trigger consequence (the window floor) is flagged in Task 3's test + the spec — the operator-sensitive shift is documented, not silent.
- Every task ends with the repo's full clean gate before its commit.

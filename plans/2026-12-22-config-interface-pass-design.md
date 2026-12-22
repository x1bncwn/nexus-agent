# The configuration-interface pass: the picker stops clobbering, the choice persists

**Status:** design — 2026-12-22. The operator's task (via the stalled live
agent's session `s-20261222-094932`): "plan interface improvements,
particularly for configuration. currently model picker changes model for
all roles, and other issues." Scope chosen: the FULL pass. Persistence
mechanism chosen by the operator: **patch `config.json` directly with an
atomic swap + a transient backup** (no new permanent files — "no need for
more clutter").

## Intent and why

The model picker has one destructive behaviour and one amnesia:

1. **The clobber.** `LlamaClient::setModel` does
   `config_.model = model; for (auto& p : config_.providers) p.model = model;`
   — the picker re-points EVERY provider, including role-reserved ones.
   The operator's `nim-distill` provider deliberately carries a small fast
   model (`nemotron-3.5-lightning-30b-a3b`); one `/model` change silently
   re-points the distiller's calls at the chat model, and since children
   inherit `parentConfig_`, the clobber propagates to every subagent too.
   The role POOLS are already tag-aware (`generalProviderPool` vs
   `roleProviderPool`); only the model is global.
2. **The amnesia.** There is no `saveConfig` anywhere — the picker's
   change is in-memory only; a restart reverts to `config.json`.

## Goals

- G1. The picker sets the model for the **general (chat) pool only**;
  role-reserved providers keep their configured model. The clobber is
  gone at the engine level AND visible-gone in the picker (which shows
  the current model per role).
- G2. The picker's choice **persists across restarts** — written to
  `config.json` with the atomic-swap + backup mechanism below.
- G3. Per-role models are **declarable in config** (no hand-editing
  `providers[].model` for every provider of a role).
- G4. The FULL configuration UI (the operator's extension): `/config` is
  a schema-driven browser + editor for the whole configuration surface
  (staged edits, schema validation, save through the writer) — knob
  discoverability is a given, not a printout. The enumerated "other
  issues" ride along: the audit's L3 (a WARN when a provider block lacks
  `api_url`) and the catalog's provider context in the picker list.

## Non-goals

- N1. No new permanent config files (the operator's "no clutter" — the
  `.bak` is transient, deleted on success).
- N2. No change to the `.local.json` overlay semantics — the operator's
  overlay still layers on top at load and still wins (an explicit overlay
  key overrides the baseline the UI wrote).
- N3. No rewriting of the operator's file beyond normalizing formatting
  (2-space indent — the file already is that); every key, value and member
  order is preserved by the parse-patch-serialize writer.
- N4. Theme/other non-model runtime knobs are NOT in this pass (the
  writer is built generically, but only the model/role surface uses it).

## Anti-goals (what would make this a failure)

- A1. A UI write that loses or corrupts the live API keys in `config.json`
  (the file is gitignored precisely because it carries them).
- A2. A picker that still changes a role-reserved model, even silently.
- A3. A write path that can leave `config.json` half-written (a torn
  file on a crash mid-write).

## Constraints

- C1. `config.json` carries the live keys + the operator's hand-tuned
  structure — the writer must preserve every member (parse → patch the
  owned keys → serialize; RapidJSON preserves member order).
- C2. The write must be atomic and reversible (A3): the temp file +
  rename pattern, with the old content restored on any failure.
- C3. Only the UI thread writes config (the agent worker never writes) —
  no writer contention; a concurrent hand-edit is last-writer-wins on the
  owned keys only.
- C4. The provider-pool lease keys on (endpoint, key) with the MODEL
  excluded — a model change never forks the lease ✓ (the 2026-12-17
  design). The clobber fix keeps that property.
- C5. The engine's role pools + the distill path take the model from the
  PICKED PROVIDER (2026-11-15) — fixing the clobber fixes the distill
  window resolution (the pool floor) for free.

## Approaches (considered, operator-picked)

- **A. Patch `config.json` directly** — chosen, with the operator's
  refinement: an **atomic swap + transient backup** (below). One file, no
  layering surprises; the app owns its own runtime choices in the file it
  already reads.
- **B. A new runtime overlay file (`config.runtime.json`)** — rejected by
  the operator ("no need for more clutter"): clean layering, but a second
  permanent file to know about.
- **C. Session-scoped, no persistence** — rejected: the amnesia complaint
  stays half-open.

## The write mechanism (the operator's "swap config", locked)

1. **Read** the current `config.json` into memory (the backup) and write
   it verbatim to `config.json.bak` (the transient backup — the visible
   safety the operator asked for).
2. **Patch**: parse the original (every member preserved), set the owned
   keys (see the surface below), serialize with the PrettyWriter
   (2-space indent).
3. **Swap**: write the serialized bytes to `config.json.new`, fsync, then
   `rename(config.json.new → config.json)` — POSIX rename is atomic: a
   reader sees either the old or the new file, never a torn one (A3).
4. **Success**: delete `config.json.bak`. **Failure at any step**:
   restore `config.json` from the backup, delete `config.json.new`, log
   the error loudly (the operator must never see a silent config loss).

The writer is a small module (`src/core/config_writer.{h,cpp}` or a
section of `config.cpp`) with ONE entry point:
`bool saveConfigKeys(const std::string& path, const std::vector<KeyValuePatch>& patches)`
— patches are (json-pointer-ish key path, value) pairs; everything else
in the file is untouched.

## The config surface (what the UI owns)

- `inference.model` — the general/chat model (the picker's chat pick).
- `inference.role_models` — NEW: an object mapping role tag → model
  (`{"distill": "nvidia/nemotron-…"}`). Applied at load: a role-reserved
  provider that declares NO explicit model takes its role's model; an
  explicit `providers[].model` still wins (the operator's explicit choice
  outranks the role default). The distill knob becomes declarable.
- **The persistence-shadow fix (the builder check's Q2, decision (a)):**
  an explicit `providers[].model` on a GENERAL-pool provider wins over
  `inference.model` at load (`config.cpp:83`) — so a pick that wrote only
  `inference.model` would silently revert wherever a provider declares one
  (the repo's own example shape does). The writer's owned surface
  therefore includes the general-pool providers' `model` keys: a chat pick
  sets `inference.model` AND CLEARS the general-pool providers' explicit
  `model` keys (they inherit the flat model — the pick actually sticks).
  Role-reserved providers' `model` keys are NEVER touched. "Everything
  else untouched" narrows to: non-model keys of any provider + the
  role-reserved model keys.
- Everything else in the file: untouched by the writer, preserved always.

## The engine fix (G1)

`LlamaClient::setModel(model)`:
- Sets `config_.model` (the flat field = the chat model) and updates ONLY
  the members of the **general pool** (`generalProviderPool(config_.providers)`
  — the "" / "assistant" tagged providers). Role-reserved providers keep
  their configured model (or their role default from `role_models`).
- The usage/gauge resets stay (a different model counts history
  differently).

**The subagent premise, corrected (the builder check caught it):**
`SubagentRunner::parentConfig_` is a copy taken ONCE at Agent startup
(`subagent.cpp:99`; `Agent::setModel` only calls `llama_->setModel` — the
runner's copy is never updated). So today's clobber does NOT propagate to
children, and after the fix, children launched later still ride the
**startup** model. This pass CORRECTS the claim and keeps the startup
snapshot — a live-sync path (`setParentConfig` with a thread contract:
setModel on UI, beginChild on worker) is a NEW threading surface for an
adjacent benefit, noted as a future option, not in this pass.
`applySubagentModelOverride` still rewrites every provider's model in the
child's copy — harmless TODAY (children never dispatch role calls: no
MemoryCapture on children), noted, left as-is.

**The window floor, scoped (the builder check's C5 finding):** both
`resolveContextWindow` call sites (`llama_client.cpp:446` init, `:597`
setModel) pass the FULL `config_.providers` — a role-reserved provider's
`max_context_tokens` still floors the CHAT window, contradicting
`provider_pool.h`'s own documented contract ("their declared context
windows must not shrink the chat window either"). This pass scopes the
floor to the GENERAL pool at both sites (the code meets its documented
contract). CONSEQUENCE, flagged: the compaction trigger can shift for
configs where a reserved provider declares a SMALLER window than the chat
providers (the operator-sensitive 2026-11-11 shape) — the shift moves the
trigger UP (a larger effective chat window), which is the contract's
intent.

## The picker (G1's visible half + G3 + G4)

- The picker (`/model` + the `ModelsFetched` dialog) shows the current
  model **per role** (chat + each reserved role present in the config) and
  picks for a chosen role (chat by default; a role selector rides the
  picker). Picking for chat writes `inference.model` (+ clears the
  general-pool explicit models — the shadow fix); picking for a role
  writes `inference.role_models.<role>`.
- **The list source (the builder check's Q4, decision (a) — MY CALL,
  grounded in the reference agent interfaces):** `listModels` today
  fetches `config_.providers[0]` — which could be a ROLE-RESERVED provider
  (a real bug). The fetch is retargeted at the **general-pool head**, and
  the dialog LABELS the source ("models from <provider>"). A role pick
  accepts a **manual/text entry** — a role's candidate models are usually
  one known specific model (the nemotron distill model), and per-role
  re-fetches would change the `ModelsFetched` event shape for a marginal
  gain (opencode's model picker is likewise a single-source list; claude
  code's `/model` likewise). Manual entry rides the same Input semantics.
- Every pick persists through the writer (G2) — the choice survives the
  restart.

## The full configuration UI (the operator's extension: "improved full configuration in the ui")

`/config` is not a printout — it is the **browser + editor for the whole
configuration surface**, schema-driven:

1. **The surface comes from `schemas/config.schema.json`** — the schema
   already documents every knob (types, ranges, defaults, descriptions).
   The UI renders the editable surface FROM the schema, so a new knob
   added to the schema appears in the UI automatically (no hand-wired
   per-knob code to rot).
2. **Browse**: `/config` opens a sectioned view — `inference`,
   `providers` (name, role, model, endpoint; keys MASKED), `subagent`,
   `mcp`, `permissions` — each row: the knob, its current effective
   value, and whether it came from the baseline, the `.local.json`
   overlay, or a UI edit.
3. **Edit**: selecting a row opens the right editor — a PickerDialog for
   enums/booleans (the TUI's existing picker), the inline Input for
   numbers/strings (the TUI's existing input semantics). Edits STAGE in
   memory (the file is untouched until save).
4. **Save**: `/config save` (or the picker's per-pick immediate save for
   the model surface) validates the staged config against the schema
   (the valijson path that already guards load), then writes through the
   atomic-swap writer — the staged patches are exactly the
   `saveConfigKeys` patch list. A failed validation blocks the save and
   names the offending knob.
5. **Secrets**: key VALUES are masked in the browse view; editing one is
   allowed but requires an explicit confirmation (the operator's file,
   their keys — read-only keys would force file editing for rotation,
   which is worse).
6. **The model surface is a first-class section**: the per-role model
   picker (G1/G3) lives INSIDE this browser (the chat pick edits
   `inference.model`; a role pick edits `inference.role_models.<role>`),
   so the clobber fix and the full config experience are one interface.

MY CALLS here (stated, not agreed; the operator delegated the UI shape —
"decide based on knowledge of other agent interfaces"): schema-driven
rendering (the schema is the single source of the editable surface),
staged edits + explicit save for the general browser (the picker's model
pick saves immediately — the operator chose persistence), masked-but-
editable secrets with confirmation. The reference grounding: opencode's
TUI (a command palette + a single-source model picker + file-backed
config) and claude code's `/config` settings view (browsable sections,
file persistence) — both keep the FILE as the source of truth and the TUI
as a careful editor over it, which is exactly the A+swap shape chosen.

## The "other issues" (G4)

- **L3**: a config WARN when a provider block lacks `api_url`
  (`config.cpp:79-83` — the audit's finding; today it's silent).
- **Overlay shadowing (the builder check's Q5, settled):** the
  `.local.json` merge is SHALLOW per top-level member — an overlay
  carrying any `inference` block replaces the ENTIRE inference subtree,
  hiding UI-written `inference.model`/`role_models` (G2 no-ops silently).
  A load-time WARN fires when the overlay shadows an owned key (the
  operator's overlay still wins — N2 holds — but the shadowing is never
  silent).
- **The writer's temp files are gitignored**: `config.json.bak` +
  `config.json.new` join the ignore list (a leftover `.bak` carries live
  keys — the existing ignores cover the historical `.sav`/`.backup` names
  but not the new ones).
- The schema (`schemas/config.schema.json`) documents `role_models` +
  the writer's ownership; `config.example.json` carries an example.
  (Discoverability is now G-given by the full config UI above.)

## What's left to the builder (the plan)

- The writer module's exact error paths + the test pins (TDD per the
  repo's rules: the parse-patch-serialize preservation pin, the atomic
  swap + restore-on-failure pin, the key-preservation pin against a
  file carrying live-shaped keys).
- The `role_models` load-time application + its pins.
- The `setModel` pool-scoped fix + its pins (the clobber regression pin:
  a role-reserved model survives a chat pick).
- The schema-driven config browser + editor (the section rendering, the
  staged-edit store, the schema validation gate, the save wiring) + its
  pins (the schema-rendering pin: a new schema knob appears; the
  validation-gate pin: an invalid staged value blocks the save).
- The picker's role selector + the per-role display + the persistence
  wiring.
- The L3 warn, the schema/example/AGENTS.md docs.
- The full clean gate (the repo's hard rule) before any commit.

## Risks

- R1. The re-serialize normalizes formatting — the operator's file is
  already 2-space JSON; values/keys/order preserved (C1/N3).
- R2. A crash mid-write leaves `config.json.bak` (the restore path logs
  loudly; the next launch can restore from it — documented).
- R3. A concurrent hand-edit + UI write: last-writer-wins on the owned
  keys; unknown keys preserved (C3).

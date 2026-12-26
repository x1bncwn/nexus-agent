# opencode — reference notes (durable, keep current)

Survey 2026-10-24. Repo: ~/claude/opencode (bun workspace, Effect-based TS).
Two-part layout: `packages/core` (session engine, no UI) and `packages/tui`
(Solid-based terminal UI). This doc records what nexus-agent already ports,
what is portable-but-unported, and design rules worth copying. File paths are
repo-relative to packages/core unless noted.

## Already ported into nexus-agent (do not re-port)

- **Part model / single render path**: assistant content as typed parts
  (text / reasoning / tool) projected from durable session events — our
  TranscriptBuffer + MbPart is the C++ descendant (message-updater.ts,
  projector.ts; our src/tui/mb_part.h, transcript_buffer.h).
- **Thinking display contract**: live header ∴ Thinking: title · N tok, settled
  ∴ ± Thought: title · duration, body kept in show mode — already ours
  (src/main.cpp thinking trio; see AGENTS.md "Reasoning display").
- **Duplicate re-emit suppression**, click-to-expand tool bodies, spinner on
  the 250ms tick — ours.

## The child lane (2026-11-15 — the one renderer, many targets)

Sources: `packages/tui/src/mini/footer.subagent.tsx`,
`packages/tui/src/mini/stream-v2.subagent.ts`,
`packages/tui/src/mini/scrollback.writer.tsx` (RunEntryContent),
`packages/tui/src/mini/types.ts` (FooterSubagentDetail/Tab).

**THE CONTRACT: one renderer, many targets.** opencode has NO "child
renderer". The child's detail view renders through `RunEntryContent` —
the SAME component that renders the parent's entries — with the same
theme and the same `separatorRows` logic. The child state is *reduced
from the same live event stream the parent uses*; only the STATE differs
(its own commits, its own dedup prefix, its own limits). That is exactly
the shape of our PaintTarget plan (plans/2026-11-14-child-lane-rendering-spec.md):
the target owns the per-lane state, the painters are shared.

**The child's detail rebuilds from the projection, then continues from
live deltas** — "detail transcripts rebuild from projected messages on
discovery, selection, and reconnect, then continue from live deltas
using the same projected-prefix dedup the parent transport uses". Our
lane's replay (step 4) + the live deltas (step 3) mirror this.

**The child's history is BOUNDED by default** (not an optimization):
`CHILD_MESSAGE_LIMIT = 80`, `CHILD_FRAME_LIMIT = 80`,
`CHILD_EVENT_BUFFER_LIMIT = 64`, `FAMILY_LIST_LIMIT = 100`. The live
view is a bounded window over the child's own stream. Our plan had the
bounded window as a phase-5 optimization — opencode ships it as the
DEFAULT; align the lane's live view to a bounded window (the full body
still lands on settle).

**The child's detail is a separate scroll surface with its own keys**:
Escape closes, Tab cycles siblings, Up/Down scroll. Our arrow protocol
(Up = parent, Down = the picker, Left/Right = siblings) is the same
shape, in opencode's keymap idiom (`session.parent` / `session.child.first`
/ `session.child.next`).

## Portable, unported

1. **Execution claim (crash marker)** — session/store.ts `claim`/`release`/
   `countResume`: a turn-in-flight write-ahead row on the session itself; a
   claim that survives to next boot marks a crashed mid-turn, resume attempts
   counted durably. nexus-agent detects nothing today — a crashed turn just
   ends silently. Port shape: `sessions.time_suspended` + `resume_attempts`
   columns + claim on turn start / release on commit (our BusyChanged "0").
2. **Keyset message paging** — session/store.ts `messages`: cursor paging on
   (seq) with direction-aware boundary, never OFFSET. We have getHistory
   LIMIT + getOlderHistory beforeId — equivalent; their cursor shape also
   types the direction (previous/next) in one call.
3. **Instruction ledger** — instruction-entry.ts / instruction-state.ts:
   typed append-only ledger of user instructions with state folding
   (activate/expire/supersede) that survives compaction; system prompt
   composed from the folded state, not from history. nexus-agent has skills
   catalog + memory KV but no instruction ledger — rules given mid-chat decay
   with compaction.
4. **Compaction with provider gating** — session/compaction.ts:
   `LLMClient.canCompact` per-request mechanism gate (auto/manual/trigger),
   template-validated summaries (a summary that does not match the required
   template is unusable, not silently accepted), explicit content-filter and
   output-limit failure classes, previous-summary chaining, and native
   compaction markers preserved in history. Our compactedHistorySummary has
   no template validation and no failure classes.
5. **Title generation** — session/title.ts: LLM-derived session titles for
   the session picker (ours shows raw ids only).
6. **Transfer / revert** — session/transfer.ts (move a session between
   directories/workspaces, remapping paths), session/revert.ts (revert to a
   message id). Both are durable-event replays over the same projector.

## Design rules worth copying

- **Durable event → projection, one direction**: the projector is the ONLY
  writer of message parts; the UI is a pure view. Our record/replay split
  (transcript_events vs painters) mirrors this — keep painters as the only
  writers.
- **Typed failure taxonomy** — to-session-error.ts maps every transport /
  provider error to a small closed set before it reaches the UI; the UI never
  string-matches error text. (Cf. our no-string-match-hacks rule.)
- **Effect/Layer discipline** (TS-only, but the shape matters): every store
  is an interface + service tag; the SQLite layer is swappable and tests run
  against temp DBs through the same tag — matches our ContextManager seam.

## Known gaps on their side (do not copy)

- The TUI package is Solid-reactive and heavy; our cpp-tui part model is a
  deliberate divergence (widget-as-source-of-truth), not a port gap.
- compaction.ts is a single 43KB module; our context_compaction.h planner is
  leaner for the same job.

## Model catalog & provider identity (2026-10-29 research)

Sources: `packages/core/src/models-dev.ts`, `packages/core/src/config/plugin/provider.ts`,
`packages/schema/src/config/provider.ts`, `packages/schema/src/model.ts`,
`packages/core/src/session/model-request.ts`, `packages/core/src/session/compaction.ts`.

### Acquisition
- Runtime fetch is `${source}/api.json` with `source` defaulting to
  `https://models.opencode.ai` (`models-dev.ts:280,347`) — **never** `models.dev` directly.
  A committed 5.8 MB snapshot (`models-dev/snapshot.txt`) is the boot-time floor;
  the KV cache holds the **raw body** + `updatedAt` + digest, TTL 5 min, and a
  byte-identical refresh is a no-op (`:273-279,300-303,330-331,362-434`).
- Cache precedence: explicit file → KV cache → bundled snapshot → network.

### Shape (provider identity preserved)
- Wire: `Record<providerId, {id,name,env[],npm,api,models}>`, each model
  `{id,name,limit:{context,input?,output},...}` (`models-dev.ts:31-77`).
- Normalized: `Snapshot[] = {info: Provider.Info (id kept), models: Model.Info[]}`;
  every `Model.Info` carries its own `limit` (`:96-132,215-247`).
- **No flattened global model→context map anywhere** — the same model id exists
  under many providers with different windows.

### Config provider → catalog provider (the crux)
- The config **record key is the provider id**. Implicit link when it equals the
  models.dev id (`config/plugin/provider.ts:54-100`).
- Otherwise the explicit key is **`canonical: "<models.dev provider id>"`**
  (`schema/src/config/provider.ts:116-125`; runtime `schema/src/provider.ts:80-91`).
  When different, the configured provider is cloned from the catalog provider's
  definition (name/package/baseURL/headers/body), then config overlays win.
- Model inheritance is per-model: catalog base looked up by
  `config.modelID ?? id`, then `id`; `limit` is copied wholesale, then a
  per-model `limit` override is shallow-merged (`provider.ts:77-100,133`).
- **Never by URL and never by npm package name.** `baseURL` is an endpoint
  override; `npm` selects the runtime package (`aisdk-native.ts:35-40,70`).
  NIM needs no catalog special-casing — models.dev's `nvidia` entry already has
  `api: https://integrate.api.nvidia.com/v1`; only header injection matches the
  URL (`plugin/provider/nvidia.ts:7-20`).

### Context resolution chain
1. catalog `limit.context`; 2. per-model config `limit.context` (merged over the
   inherited limit); 3. default **200 000 context / 32 000 output** for unknown
   models (`schema/src/model.ts:129-144`).
- Request output budget: `min(limit.output || 32k, 256k, room left in window)`;
  summary requests cap at 32k (`session/model-request.ts:87-97`).
- Compaction window = `limit.input || limit.context`; ≤0 = unknown → no
  auto-compaction; summary request assumes 200 000 (`session/compaction.ts:101-103,849-856`).

### Model list
- Picker = merged in-memory catalog (`model.list` → `Model.available()`, sorted by
  release date), with full `limit` exposed to the UI (`server/handlers/model.ts`,
  `core/model.ts:223-226`). No generic `/v1/models` client for arbitrary
  OpenAI-compatible endpoints. Live discovery exists only per provider
  (Ollama/LM Studio/vLLM `max_model_len`, Modal `context_length`, Copilot) and
  **overwrites the catalog model record in place**, catalog value as fallback.

### Explicitly NOT present
- No URL→catalog matching; no npm→catalog matching; no extra models.dev-id field
  beyond `canonical`; no global flattened map; no hardcoded per-model table;
  no direct `models.dev/api.json` fetch; no generic `/v1/models` client.

### What nexus ports
1. Preserve provider identity in the cache/in-memory catalog (provider → model →
   window). 2. Link a configured provider by id: explicit new config knob
   (our analog of `canonical`) wins, else the provider's identity string.
   3. Never match by URL. 4. Resolution: provider-scoped exact → provider-scoped
   sparse-key tail → global exact only when unambiguous → 0 (nexus policy: never
   guess; opencode's 200k default is deliberately NOT ported because a wrong
   window is worse than a loud "unknown"). 5. Refresh on miss once per process
   (a fresh-but-outdated cache is still a miss).

## The child-lane rendering contract (checked 2026-11-16 — the parity work)

opencode's contract is **one renderer, many targets**: a session's parts are
painted by the SAME component as the parent's — the same theme, the same
separator rules, the same behaviors (the expansion, the markdown, the
recording, the replay, the diff coloring, the marquee). Our port
(`PaintTarget` in main.cpp, the 2026-11-16 parity plan) is that contract:
the painters read a current target; a child lane owns its own target.

The upstream delta we checked (2026-11-16, ~/claude/opencode):
- `refactor(core): remove the unused foreground path from SubagentJob`
  (#63223) and `remove leftover foreground subagent and reattach code`
  (#63392) — opencode has ONLY the background child path; the foreground
  child's output inlines into the parent's transcript. We keep both (the
  foreground child inlines ✓, the background child gets a lane ✓) — the
  background lane is the one the parity work made 1:1 with the main ✓.
- `feat(core): report subagent results to the parent every time a child
  goes idle` (#63209) — the child's result reaches the parent on IDLE, not
  only on exit. Our settle-notice routing (src/core/settle_route.h) has
  the same shape ✓ (a live turn steers the notice in ✓, an idle agent gets
  it as the next prompt ✓).
- `refactor(core): remove the subagent notify option` (#63413) — the
  notify knob is gone; the result reporting is unconditional ✓.

Nothing in the delta changes the RENDERING contract above ✓ — the parity
work stands as ported ✓.

## Reasoning persistence + the parts model + home-memory (investigated 2026-12-25)

**The parts model.** `AssistantContent = Schema.Union([AssistantText,
AssistantReasoning, AssistantTool]).pipe(Schema.toTaggedUnion("type"))`
(`packages/schema/src/session-message.ts:208-211`) — assistant content is exactly
text | reasoning | tool. `AssistantReasoning` (`:198-206`): `type` tag, `text`,
optional `native` (provider-owned replay data, "echoed back verbatim", `:42`),
optional `time`. Storage: SQLite (drizzle) — `session_v2`, `session_message`,
`session_part` (`packages/core/src/session/sql.ts:31-133`); ONE ROW PER PART
(`projector.ts:629` "each assistant part is its own session_part row"), parts
stored as JSON in `data` with a `type` column.

**Threading (the to-llm-message rules).** `to-llm-message.ts:299-317`: reasoning
replays WITH `native` metadata only when `canReplay` (same model + same credential
— `:264-265` "Item IDs, encrypted reasoning and signatures belong to the model and
the account that produced them"); otherwise PLAINTEXT only (`:298` "Let the
destination adapter handle readable reasoning after a model/provider switch"). CUT
rule: "reasoning is only replayed once the model moved on to output" (`:276-278`)
— dangling reasoning from a cut/aborted stream is dropped. Empty reasoning dropped
(`:334`).

**Compaction.** The compaction request INCLUDES reasoning (it is "the conversation
as the runner would send it", `compaction.ts:886-887`); token estimates COUNT it
(`:1318-1322` `estimatePart`: text || reasoning → Token.estimate). But the
shrink/overflow fallback flattens history to text and DROPS reasoning (`:748-753`
"leaves out reasoning, media, and instruction updates"; `flattenMessage:1129-1158`
handles only text/media/tool-call/tool-result). Post-compaction history restarts
from the summary (`:1053-1056`).

**home-memory — the only fact lifecycle in either codebase.** A file-based personal
memory workspace (`packages/core/src/plugin/home-memory.ts`, plugin
`opencode.home-memory`), gated + local-only (`:74-76`), under `<data>/files/memory/`
(`:79-90`). NOT auto-loaded — "nothing in it is loaded automatically, so look here
before asking the user something they may have told you before" (`:44`,
discovery-not-injection). Lifecycle = a DAILY maintenance agent run (`:193`
`if (now - state.last < DAY) return`): collects recent transcripts (newest 100,
`:164-186`), prompts a hidden ARCHIVED session ("Memory maintenance", `:155-161`)
to save new facts / update+delete stale / merge+split files (`:60-63`). Bounded
inputs (`:17-21`: MESSAGE_LIMIT 4000, SESSION_LIMIT 40K, TOTAL_LIMIT 200K). The
maintenance transcript EXCLUDES reasoning (`:126-129` — text parts only). Watermark
state under `state/global` (`:15`).

**Takeaway for nexus-agent:** opencode's parts union + the canReplay/cut threading
rules are the DIRECT model for our parts mirror (the plan's Task 1/4). Its
home-memory daily-LLM-maintenance lifecycle converges with claude-code's autoDream
(both: a scheduled LLM pass over a capped transcript feed, dedupe/evict by
instruction). Its compaction split (count reasoning in the estimate, EXCLUDE it from
the shrink flatten) maps to our `messageText`-counts / summarizer-sees decision —
and its "exclude reasoning from the flattened summary feed" is the one place it
diverges from claude-code (whose summarizer SEES thinking); we followed claude-code
(the durable facts live in the thinking).

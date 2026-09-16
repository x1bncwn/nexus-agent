# Interface Visual Refresh — "Nexus Elegant" Plan

**Status:** LARGELY IMPLEMENTED (updated 2026-09-16)
**Started:** 2026-09-12

**Shipped since drafting:** theme registry `src/tui/theme.h` (NexusElegant + ClaudeDark + the 5 cpptui built-ins behind `themeNames()`/`themeFromName()`), config `theme` knob (default `claude`) wired through config + schema, `/theme` live PickerDialog; borderless visual refresh (flat Vertical/Horizontal containers with panel_bg separation and a `> ` prompt gutter — supersedes the Border-frame focus work in P1); status-bar color-coding (violet busy spinner, bold model name, green→amber→red context gauge). Companion transcript work: `plans/2026-09-14-transcript-redesign.md`.
**Scope:** `src/main.cpp` (theme block + role/styling lambdas + status bar) and `src/tui/*` only. No transport/LLM/schema changes.
**Builds on:** `plans/2026-09-03-interface-improvements-plan.md` (which closed status-bar P1).
**Reference:** claudex is the primary interface/featureset lead (`~/claude/Claudex`). Its theming vocabulary — semantic named roles (`claude`, `success`, `userMessageBackground`, `briefLabelYou`/`briefLabelClaude`, `selectionBg`, `fastMode`) — is the model for this refresh, mapped onto cpptui's fixed `Theme` struct.

## Diagnosis (why it looks flat vs claudex)

1. **The palette is a muted Catppuccin-Mocha fork** (main.cpp:216–230). It deepens backgrounds and dims placeholders but leaves the *accent hues* (§`primary` `#89B4FA` blue, `success` `#A6E3A1` green) at pastel Catppuccin values. Against a `#16161E` background these pastels read as washed-out; they lack the single high-chroma "signature" accent that makes claudex pop (its `claude` purple `#BD93F9`, `planMode` green `#50FA78`, `fastMode` pink `#FF79C6`).
2. **No focus affordance.** `border_focus` (blue) exists in cpptui but the convo/prompt frames are `Border` widgets whose focus styling is never driven by key state; the prompt box never visually "lights up" when the cursor is active.
3. **Roles are under-differentiated.** "you" vs "agent" differ only by label color + a faint `#26263A` band (appendLine 305–327); tool lines fall through to `secondary`; there is no distinct visual tier for reasoning/tool/system vs. the agent's prose.
4. **Status bar is wallpaper-gray.** Sections 1–3 are all `input_placeholder` (`#6C7086`); the context gauge, model name, and spinner share one gray. Claudex color-codes these (`rate_limit_fill` vs `rate_limit_empty`, `fastMode`, `briefLabel*`).

## Design system (the "signature")

**Signature element:** a single **violet "nexus" accent** (`#A78BFA` / shimmer `#C4B5FD`) reserved for the agent's own label + the active prompt border + the focused spinner. Everything else resolves to a quiet, warm-gray surface hierarchy. One high-chroma point of light in an otherwise near-black terminal — the same "spend your boldness in one place" move that makes claudex memorable, but violet instead of claudex's already-taken purple/pink/green, so it is *ours*.

**Palette (4 named surface + 4 named accent):**

| Role | Value | Purpose |
|------|-------|---------|
| `background` | `#121117` | deeper than today's `#16161E` — true near-black |
| `panel_bg` / `input_bg` | `#1B1A21` | warm surface, subtle lift |
| `border` | `#2E2D38` | hairline frames, quiet |
| `border_focus` | `#A78BFA` λ | the one accent leaking into chrome |
| `foreground` | `#E2E0E7` | body text |
| `primary` λ | `#A78BFA` | you-label, active accent |
| `success` | `#7EE6A0` | agent label, done-state |
| `warning` | `#F5DEA3` | spinner-busy, `[cmd]` label |
| `error` | `#FF7B88` | errors |
| `secondary` | `#8A8795` | tool/system dim text |
| `input_placeholder` | `#5B5866` | placeholder + status-bar gray |
| `selection` / `hover` | `#2A2936` | list/picker highlight |
| `userMessageBackground` | `#26242E` | the you-row band |

(λ = the single violet accent `#A78BFA`; shimmer `#C4B5FD` reserved for the live/spinner highlight.)

**Type scale** (terminal: weight + italic are the only "faces"): bold for role labels + section headers; italic-dim for reasoning/tool/system; roman for prose. Same system as today but with roles *mapped to the new accent set* so tiers read at a glance.

## Phases

### P1 — Theme: deepen + single accent + focus chrome
- [ ] Replace the manual override block (main.cpp:221–230) with the palette table above; set `border_focus = #A78BFA`, `selection`/`hover` to the surface lift, and add `table_header_*` derived from the new chrome.
- [ ] Give the **prompt box** a focus affordance: toggle its `Border` style/color when the `Input` gains/loses focus (`input->set_on_focus`/`set_on_blur` hooks, if cpptui exposes them; else drive from key state). Active = violet `border_focus`; inactive = hairline `border`.
- [ ] Same focus reflection on the **transcript** frame so the eye knows where the cursor lives.

### P2 — Role styling (the "reads like claudex" tier)
- [ ] `appendLine` remap (main.cpp:305–327): `you:` → violet `primary`; `agent:` → green `success`; `[cmd]`/`·cmd` → warm `warning`; `·tool`/`·info` → italic `secondary`; `!error` → `error`. Keep the `you` band but tune to `userMessageBackground` `#26242E`.
- [ ] Reasoning/thinking block (flushFeed 538–605): keep italic-dim but swap `input_placeholder` for `secondary` so thinking ≠ status-gray.
- [ ] Agent label in `liveReplyPara` (599) and final `ReplyChunk` (670) must use the **same** green `success` — no divergence between live and final text.

### P3 — Status bar: color-coded, not wallpaper
- [ ] Model name (section 1) → bold `foreground`, not gray.
- [ ] Context gauge (section 2) → gradient logic: `<50%` `success`-hued dim, `50–79%` `warning`, `≥80%` `error`; keep the `pretty()` K-formatter.
- [ ] Spinner (section 0) → violet `primary` while busy (the signature accent at the one place it's always visible); green idle dot.
- [ ] Hint (section 3) → `secondary`.
- [ ] Add `border_focus`-colored **idle indicator** so the bar isn't monotone when quiescent.

### P4 — Small polish for "elegant"
- [ ] Uniform border titles: sentence-case, no trailing spaces inconsistency (`Files`, `nexus-agent`, `prompt` → consistent width/align).
- [ ] Reduce the `you` band to a left gutter (2-char violet rule) instead of full-width, to cut the "faint gray slab" look.
- [ ] Scrollbar thumb → `selection` so it recedes; track → `background`.

## Out-of-scope (separate tracks)

- **Subagent model inheritance** is a **claudex** concern, not nexus-agent (nexus-agent has no subagents yet). Resolution notes below.
- Feature work (command palette, search, diff view) is *not* part of this visual refresh — it belongs to the existing `2026-09-03` plan's open phases.

## Reference: claudex subagent-model fix (why subagents fail on NIM)

`Claudex/src/utils/model/agent.ts` — `getAgentModel(agentModel, parentModel, ...)` resolves a subagent's model in this priority:

1. `CLAUDE_CODE_SUBAGENT_MODEL` env (top).
2. tool-specified model.
3. the agent's `model:` frontmatter (default `'inherit'` — `getDefaultSubagentModel()` returns `'inherit'`).
4. `'inherit'` → `getRuntimeMainLoopModel(parentModel)` = **parent's model**.

Failure mode on NVIDIA NIM: a subagent whose `model:` is a hardcoded alias (`sonnet` / `opus` / `haiku`) is resolved by `parseUserSpecifiedModel()` to Anthropic canonical IDs (`claude-sonnet-4-6` / `claude-opus-4-6`), which NIM does not serve → the request 404s/errors. Fix = set each subagent's `model:` to `inherit` (or omit it), OR export `CLAUDE_CODE_SUBAGENT_MODEL=<nim-model-id>` to force a specific model on every subagent. This is a config change in claudex's `~/.claude/agents/*.md` (or `.claude/agents/*.md`), *not* a nexus-agent code change.
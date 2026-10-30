# Claudex — reference notes (2026-10-24)

Source: ~/claude/Claudex — a fork of the Claude Code source adding an
OpenAI-compatible provider shim, NVIDIA AI (NIM) support, a multi-provider
router, a Telegram gateway, and local inference (Ollama, Atomic Chat).
Bun/TypeScript, React+Ink UI, ~800KB main.tsx (bundled/leaked-source shape).

## What nexus-agent already ported (shared ancestry)

We did not port FROM Claudex; both trace to the Claude Code design:
- Per-provider config knobs (NIM/api_url/model/env) — our Provider struct
  (src/core/provider.h) is the same data-driven idea, without the fork.
- Multi-provider routing — our api_key_rotator covers the rotation half;
  Claudex adds a "smart" router layer on top (see Portable below).

## Portable / unported

- **SessionMemory** (src/services/SessionMemory/sessionMemory.ts) —
  maintains a markdown notes file about the LIVE conversation, updated by a
  FORKED SUBAGENT in the background at threshold gates (message-count +
  tool-call-count via countToolCallsSince / hasMetUpdateThreshold in
  sessionMemoryUtils.ts). Never interrupts the main turn; cache-safe params
  via createCacheSafeParams so the fork doesn't poison the parent's KV
  prefix; extraction token accounting recorded per pass. Direct input for
  our memory-system gap analysis (handoff queue item 4): same problem as
  qt-irc-test's distill worker, solved with thresholds + fork instead of
  ledger + worker thread.
- **extractMemories** (src/services/extractMemories/) — durable-fact
  extraction with its own prompt set (prompts.ts); sibling of SessionMemory
  aimed at cross-session facts rather than in-session notes.
- **contextCollapse** (src/services/contextCollapse/) — minimal index.ts
  today; tracked as the seam for collapsing stale context blocks.
- **Telegram gateway** (telegram-gateway/) — a remote-control surface for
  the agent over chat; not relevant until we grow a headless/remote mode.
- **Provider shim architecture** — Claudex implements the whole Anthropic
  tool contract over foreign OpenAI-compatible endpoints so unmodified
  Claude Code tools "just work". We inverted this: native OpenAI tools at
  the engine with provider-compat knobs (send_native_tools etc.) — ours is
  the leaner contract; theirs is the compatibility-maximizing one. Worth
  remembering when a provider refuses native tools but speaks the
  Anthropic shape.

## Design rules worth copying

- **Threshold-gated background extraction**: background memory writes
  trigger on activity counts, not timers alone — cheap to port into our
  JobRegistry/idle-pump loop (fire the extraction as a worker-thread job
  when N tool calls accumulate, never mid-stream).
- **Cache-safe fork params**: when forking a subagent for background work,
  explicitly create a cache-safe param set so the child's system/context
  prefix doesn't invalidate the parent's cached prefix — pairs with our
  KV-cache-effect discipline noted in deepseek-harness.md.
- **Fork maintenance**: Claudex keeps a heavily-modified fork synced to a
  fast-moving upstream — the same discipline as our vendored nexus-tui:
  minimize surface area, log every patch with a reason, re-vendor rather
  than pile local fixes.

## Non-portable

- Phone/Android packaging (ANDROID_INSTALL.md), voice/STT services,
  remote-managed settings, analytics/GrowthBook gating — product surfaces
  outside our single-binary TUI scope.

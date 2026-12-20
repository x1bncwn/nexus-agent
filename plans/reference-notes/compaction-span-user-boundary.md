# The compaction span that collapsed to nothing (the child-lane compaction defect)

**Status:** root-caused 2026-12-13 against the operator's live audit run
(session `s-20261213-162631`, child `…-sub-3`). FIXED 2026-12-15 in the
2026-12-13 workstream plan (`nexus::selectCompactionSpan` in
`src/core/context_compaction.h` ✓). Probe: `tests/test_context_compaction.cpp`
(the span's boundary rules ✓).

## The symptom

A child agent's context climbed to **258194 / 262144 tokens (98.5%)** and
never compacted. The parent session compacted normally (370 messages
summarized). The per-run log carried a line every ~30 s:

```
[compaction] skipped: the overflow is below the summarize threshold (868 < 1000 tokens)
```

868 tokens is the SPAN — the part the summarizer would have replaced. On a
223 562-token surface, the span was the 3 685-byte seed row and nothing
else, so the minimum-summarize economy rule refused the pass and the
226 759-token prompt shipped unchanged, round after round.

## The root cause (reproduced offline, not guessed)

`nexus::selectCompactionSpan` (`src/core/context_compaction.h`) picks the
cut in two steps: a token-budget walk backward from the newest node, then
two boundary rules.

**RULE 1 (the defect)** moved the cut back to the nearest preceding row
whose PROJECTED role is `user`:

```cpp
std::size_t back = tailStart;
while (back > 1 && roleAt(back - 1) != "user") --back;
if (back > 2) tailStart = back - 1;
```

In a **child lane** the conversation is ONE exchange: the seed, the
operator's prompt, then 32 assistant rounds × ~8 tool results each. The
only `user` rows are the seed and the operator's prompt at the FRONT. The
budget walk landed on a tool row 160 nodes back from the front, RULE 1
walked the cut all the way forward to the prompt row, and the span
collapsed to `[seed]` — 868 tokens.

The parent escaped by luck: its tool results project as `user` rows
(unpaired → the legacy folded user row), so the nearest `user` row was
always nearby and RULE 1 moved the cut by a node or two. The SAME defect
therefore bites the parent as soon as its results pair correctly — the
probe above shows the parent's own post-compaction span is now one node
too. "Compaction worked before" is explained: it worked while the cut
happened to land on a `user` row.

Offline reproduction (the repo's own fold/project/select code against the
real event log, read-only):

```
events=357  fold.nodes=199  projected=199  estimate total=223562 tokens
window=262144 ceiling=222823 keep=15000
tailStart=163 (role@tail=tool)  tailTokens=13676
span nodes=1  before=868 tokens  span seqs=1..1
```

## Why opencode's rule does not port verbatim

`~/claude/opencode` — `packages/core/src/session/compaction.ts`,
`recentStart()`:

```ts
const dropped = Math.min(oldestToDrop(entries, size, keep), entries.length - 1)
// Start at a user message so an assistant's tool calls and results stay together.
const userBoundary = entries.findLastIndex((entry, index) => index <= dropped && entry.message.type === "user")
if (userBoundary > 0) return userBoundary
```

The SAME shape: the tail is pushed back to the last user message. It works
in opencode because a tool call and its result are **parts of ONE
assistant message** (`SessionMessage.Info`), so the surface alternates
`user / assistant` and the last user message is at most one assistant
round away.

nexus's SURFACE is different: `tool/result` is its own event, so the
projected surface is `assistant, tool, tool, …, assistant, tool, …`. An
agentic loop is dozens of rounds with **no user row inside it**. Applying
opencode's rule unchanged hands the whole loop to the tail and leaves the
span nothing — the exact collapse measured above.

The portable lesson: **a boundary rule that moves the cut BACKWARD must be
bounded by the local structure of the surface.** The nearest valid
boundary is the assistant row that owns the tool run, not the last user row
in the session.

## The fix (shape, not code)

1. The token-budget walk stays (the tail stays bounded by `keep`).
2. A cut that lands on a `tool` row moves back to the **owning assistant**
   (one tool run — local, already RULE 2's intent).
3. The `user` preference becomes **local**: the cut moves back one row only
   when the row immediately before it is a `user` row (the tail then reads
   as one whole exchange). The unbounded "nearest user row anywhere" search
   is deleted.
4. The span must stay non-empty (the `back > 2` guard's intent) — the
   local rule must not empty it either.

The result on the live child's log: the span becomes the 160 older nodes
(~210 K tokens) and the tail the newest ~15 K — a compaction that actually
reduces the context instead of refusing it forever.

## The blind spot worth remembering

`projectSurface` maps a `tool/call` event to role **`user`** (the
`else` branch), because the tool call is not one of the four modelled
roles and its payload has no `message.content`. Those rows carry no text
(cost 0) but they ARE `user` rows for the boundary rules — so a rule that
trusts the projected role is trusting a row that is not a user turn. Any
future boundary rule must ask the SURFACE (`node.type`) for the row's
kind, not the projection's role.

## The outcome (2026-12-15)

- The seam: `selectCompactionSpan` walks back over the tool run to the
  owning assistant ✓ and then moves back ONE row only when the row right
  before the cut is a `user` row ✓. The unbounded "nearest user row
  anywhere" search is deleted ✓.
- The pin: `tests/test_context_compaction.cpp::test_span_boundary_is_local`
  — RED (the span held 1 node, not 11 — the cut had walked back to the
  seed ✓) → GREEN ✓. The four existing span pins are unchanged ✓.
- Verified against the REAL child logs (a read-only probe over the
  production DB — `mode=ro` ✓, no row touched ✓): sub-1's span is 197
  nodes / 164 811 tokens (it was 868 ✓), sub-2 148 / 206 660 ✓, sub-3 160
  / 207 673 ✓.
- Ruling (left as-is, for the operator): the legacy `planCompaction`
  planner has the same unbounded search, but it is DEAD in production
  (only the tests call it — the live path is the surface planner ✓). It
  was left unchanged and is noted here rather than fixed silently ✓.

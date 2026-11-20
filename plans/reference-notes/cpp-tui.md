# cpp-tui (upstream) — reference notes

Source: `~/claude/cpp-tui` — a clone of **jonoton/cpp-tui**, the upstream of
our vendored TUI (`third_party/nexus-tui/`). Single header `cpptui.hpp`
(~18k lines), namespace `cpptui` (renamed to `nexustui` in our fork).
Surveyed 2026-11-20 (the lane-view bundle).

## Where we stand

| | commit | date | note |
|---|---|---|---|
| our vendored base | `d7a4d0b` | 2026-10 | "macOS clipboard, base64 padding, UTF-8 selection fixes" |
| upstream HEAD | `97187db` | 2026-11-12 | "Redesign docs site and README" |

Upstream is **5 commits ahead** of our base, and one of them rewrites the
input layer wholesale (`4ab884e`, 549 insertions / 102 deletions in
`cpptui.hpp`).

Our fork carries **11 documented patches** (`third_party/nexus-tui/README`),
including the ones upstream now supersedes (the ESC flush, the UTF-8 key
assembly's predecessor, the CSI/SS3 cursor keys).

## What upstream changed since our base (re-vendor inputs)

- **`3ab1f31` (#8)** — *Escape followed by a mouse report parsed as
  Alt+Escape*: a second ESC now emits the **previous** ESC as a standalone
  Escape key (`alt = false`) and keeps the second ESC as the prefix of the
  next sequence. This is the behavior our fork must adopt (we are still on
  the old path, where the second ESC becomes `Alt+ESC`).
- **`3690d52` (#9)** — ESC dropped when the key arrives as a VK-only record
  on Windows.
- **`1736a53` (#11)** — copyright + SPDX header.
- **`4ab884e`** — the big one: UTF-8 input assembled into a single Key
  event (a new `Event::text`), bracketed paste kept intact across read
  gaps, **CSI parsed per ECMA-48** (private/unknown sequences ignored),
  **SS3 cursor/Home/End + F5–F12 + modified F1–F4** added, Alt/Ctrl keys
  made non-printable (AltGr stays printable), Windows wide-console input
  APIs + UTF-16 surrogate pairs, clipboard SIGPIPE/exit-status fixes,
  resize debounce, timer/key-binding callback safety.
- **`97187db`** — docs/README redesign.

**Re-vendor note:** the re-vendor must re-land our 11 fork patches onto this
new base — several of them (the ESC flush, the UTF-8 handling, the CSI/SS3
keys) are now upstream's job. That is its own project; the lane-view bundle
only makes one new patch upstreamable.

## The Alt/meta-prefix gap (our patch, 2026-11-20)

Terminals send Alt+arrow in two shapes:

- **CSI form** `ESC [ 1 ; 3 A` — upstream decodes it (`key = 1065`,
  `alt = true`) via the modifier mapping (`mods = p2 - 1`; `mods & 2` →
  alt). Works today, ours and upstream's.
- **Meta form** `ESC ESC [ A` — **neither** upstream nor our fork delivers
  an Alt-modified cursor key: upstream emits a standalone Escape and then a
  **plain** arrow (`alt = false`); our older base emits `Alt+ESC`, `[`,
  `A` as three key events.

**The patch (library-side, `VTParser`):** keep a `meta_pending_` flag in
the Escape state; when the second ESC arrives, emit the previous ESC as a
standalone Escape (upstream's #8 semantics — this preserves the
double-Esc interrupt) and mark the sequence meta-prefixed; when the
meta-prefixed CSI/SS3 sequence completes, set `event.alt = true`; clear
the flag on every state exit and in the flush path.

**Where it lands:** our vendored fork (`third_party/nexus-tui/`), with a
`README` entry recording the upstream intent — **never** as app-side code
in `src/main.cpp` (the operator's rule: "we want patch from upstream; if we
revendor or patch later app code would become unnecessary").

**Publish rights (verified 2026-11-20):** we **cannot** push to
`jonoton/cpp-tui` — SSH authenticates as `x1bncwn` and the push is denied;
there is no `x1bncwn/cpp-tui` fork; the clone's HTTPS remote has no stored
credentials and no `gh` CLI is installed. The patch is therefore staged in
the fork, with an optional unpushed upstream-ready commit in
`~/claude/cpp-tui` for a PR when write rights exist.

## Portable, not yet ported

- `Event::text` (the assembled UTF-8 text of a key) — our fork's `Input`
  still inserts bytes through its own path; upstream's model (one key event
  carrying the whole character) is the cleaner contract for non-ASCII
  input.
- "Alt/Ctrl keys are non-printable" — upstream refuses to insert `Alt+x`
  text; our fork has no such rule.
- `VTParser::flush()` (upstream's name) vs our `flushEscape()` — the same
  idea, different spelling.
- SS3 cursor/Home/End + F5–F12 + modified F1–F4 key codes — upstream's
  table is wider than ours.

## Already ported (shared ancestry)

- The single-header widget model, the `StyledText` span model, the
  `ScrollableVertical` / `Paragraph` / `Input` contracts — our fork is a
  renamed upstream with 11 measured deltas (see
  `third_party/nexus-tui/README`).
- The wrap-layout cache (our patch 1) exists because upstream re-wraps on
  every render; upstream has not adopted it.

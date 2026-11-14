# Session management + the context mechanism — design

Date: 2026-11-13
Status: **approved by the operator (2026-11-13) — the work order below landed
on 2026-11-13/14**
Scope: the operator's session-management task (rename / delete / backup / export),
the live defects found in the operator's live test, and the "a session is too
large for the model" mechanism.

The opencode reference (`~/claude/opencode`, subagent report 2026-11-13) is the
contract where it has an answer. Our substrate differs (SQLite + a typed event
log, not drizzle + a message/part table), so we mirror the *shape*, not the code.

---

## 1. The operator's picks (2026-11-13)

| Question | Pick |
| --- | --- |
| Where do rename/delete/export live? | **Picker keys + slash commands** |
| Export format? | **Both markdown + JSON** |
| How does a job completion appear? | **The row flips + a one-line notice** |
| Which context window? | **Keep the catalog's 262144** (`inference.max_context_tokens` overrides) |

---

## 2. What the log/table state is today

- `session_events` — the typed log (the record). Per session: contiguous `seq`,
  a `type` from the vocabulary, a JSON `data` payload. The model's context is
  the **fold** over it (`session_fold.h`) → the **projection**
  (`session_projection.cpp`) → the provider's messages.
- `transcript_events` — the UI-side record (one row per painted transcript
  row). The replay path reads it.
- `conversation_history` — **legacy**. No longer written (commit `ed03f32`).
  Still read by: the request build's fallback, `listSessions`' join, and the
  `history` tool.
- `sessions` — the registry: `session_id, created_at, last_used`. **No title.**
- `compactions` — the durable checkpoint table (a Phase-1 artifact; the
  surface carries the checkpoint now).

---

## 3. The data changes

### 3.1 `sessions` gains a title

```sql
ALTER TABLE sessions ADD COLUMN title TEXT;   -- nullable, migration-safe
```

The guard: `PRAGMA table_info(sessions)` → add the column only when absent
(the DDL runs on every open, so it must be idempotent).

**The id never changes** — opencode parity (`packages/core/src/session.ts:200`:
the rename writes the title column only). Our ids stay `s-YYYYMMDD-HHMMSS` /
`ses-<epoch-ms>` / operator-named.

### 3.2 `ContextManager` — the new API

```cpp
/// The session's human-readable title ("" = untitled). The id never changes.
bool renameSession(const std::string& sessionId, const std::string& title);

/// The registry rows: id, title, last-used. NO conversation_history join —
/// the legacy table is not a source anymore.
struct SessionInfo {
  std::string id;
  std::string title;
  long long lastUsed = 0;
};
std::vector<SessionInfo> listSessions();
```

`listSessions`' ordering stays **newest-used first** (the `--resume` contract,
AGENTS.md). The `lastUsed` comes from `sessions.last_used`; a session that only
exists in the log still gets a `sessions` row (every `setSession` touches it).

### 3.3 `eraseSession` — the cascade is complete

Today it deletes `conversation_history, agent_memory, sessions,
transcript_events, compactions` — and **leaves `session_events` behind**
(`context_manager.cpp:394-400`), so a deleted session's model context survives
as a ghost. The fix: add `DELETE FROM session_events WHERE session_id = ?`
(the typed log IS the record — it must go with the session).

The live session stays protected (`protectedSessionId_` — the existing guard).

### 3.4 The export (md + json)

The export reads the **fold** (the surface), not the raw log, so the exported
transcript is exactly what the model saw.

- **Markdown** (opencode's TUI shape, `packages/tui/src/routes/session/index.tsx:3752-3782`):
  `# <title>` / `**Session ID:** <id>` / `## User` / `## Assistant` / `## Tool`
  sections, one block per projected message. The system node is skipped.
- **JSON**: `{"session": {"id","title","createdAt","lastUsed"}, "surface": [...],
  "events": [...]}`. `surface` = the projected messages; `events` = the raw
  typed log (the machine-readable record — the input a future import accepts).

Both are written to the **cwd** as `session-<id>.md` / `session-<id>.json`
(opencode's `session-<uuid>.md|.json` naming), with the path reported in-band.

### 3.5 The backup

`ContextManager::backupDatabase(path)` already exists (the SQLite backup API —
a consistent snapshot, WAL-safe). The operator asked for "backup": expose it as
`/backup [path]` (default `nexus-agent-backup-<epoch>.db`). opencode has **no**
backup feature (the subagent found none) — ours is a superset.

---

## 4. The UI

### 4.1 The `/sessions` picker — the per-row actions

The picker keeps its shape (Up/Down/Enter/Esc) and gains **row keys**:

| Key | Action |
| --- | --- |
| `Enter` | **switch** to the session (flush + replay — the fix below) |
| `r` | **rename** — a prompt dialog with an `Input` widget; Enter commits, Esc cancels |
| `d` | **delete** — two-press confirm (opencode parity: the row flips to "press d again to confirm", `dialog-session-list.tsx:262-288`) |
| `x` | **export** — writes the markdown + the JSON, reports both paths |
| `Esc` | close |

The row label: **the title** (or the id when untitled) + the updated time —
opencode shows the title with a date category (`dialog-session-list.tsx:144-195`).
Our current label is the bare id.

### 4.2 The switch must flush + replay — THE LIVE DEFECT

`main.cpp:3523`'s `pick` lambda calls `agent.setSession(id)` but **never**
`replayTranscriptForSession(id, /*clearFirst=*/true)`. The `/session NAME` path
does (line 3498). That is the "all sessions appear to be displaying in the same
display buffer" report: the previous session's rows stay on screen and the new
session's history is never painted.

The fix: the picker's `pick` calls the same replay path. One line, the existing
lambda — and the picker must also record the switch (the transcript's first row
is the "session → <id>" line, as `/session` does).

### 4.3 The slash commands

| Command | Effect |
| --- | --- |
| `/new` | a fresh session (the id: `ses-<epoch-ms>`) — opencode's `session.new` |
| `/rename [title]` | rename the current session (no arg → the prompt dialog) |
| `/delete [session]` | delete (the current session when no arg; two-press confirm in the picker) |
| `/export [session]` | export the markdown + the JSON |
| `/backup [path]` | the whole-DB backup snapshot |
| `/sessions` | the picker (unchanged, now with the row keys) |

`/session NAME` and `/session delete NAME` stay (the existing commands).

### 4.4 The settle notice — THE LIVE DEFECT

Today every injected message (operator steer **and** job notice) is echoed as
`info("steered into the turn: " + s.text)` (`llama_client.cpp:4217`) and paints
as a top-level info row. A background job's completion therefore reads as if
the operator had typed it, and it lands detached from the row that launched the
job.

The fix (the operator's pick):
- **Notices** (the `notice` flag — job settles, subagent settles) get their own
  wording: `background job <id> completed — delivered to the turn` (no
  "steered" wording). The **operator's** steers keep the steer wording.
- **The launch row flips**: the row whose result reads `Background job <id>
  started` becomes `background job <id> — completed (exit 0)` (the status from
  the notice body). The completion stays attached to its own job.
- The notice row itself is one dim line; the output tail stays collapsed (the
  full tail rides to the model, not to the pane).

---

## 5. The context mechanism — "a session too large for the model"

The operator's live session: **210 KB of log in 7 turns**, one `tool/result`
alone = **40 KB** (a raw git diff). Every tool result is shipped **verbatim**
in every request → the context grows fast and the session outgrows the window.

**THE MEASUREMENT (2026-11-14 — measure before changing ✓):** the live
sessions' tool results were **296.6 KiB over 76 results** (max 25.2 KiB ✓)
and **113.8 KiB over 32** (max 39.1 KiB ✓). The caps:

| cap | saved (session A) | saved (session B) | results cut |
| --- | --- | --- | --- |
| 50 KiB (opencode ✓) | **0.0 KiB** | **0.0 KiB** | 0 |
| 16 KiB | 15.5 KiB (5.2%) | 23.1 KiB (20.3%) | 4 / 1 |
| 8 KiB | 66.6 KiB (22.5%) | 42.7 KiB (37.5%) | 9 / 4 |

opencode's 50 KiB would have saved **NOTHING** on our traffic ✓ → the cap
is **16 KiB / 1000 lines** ✓ (the job registry's settled retain is the same
16 KiB ✓ — one number for "what the model may hold" ✓).

**The fix:** the tool output's inline copy is bounded **in the projection**
✓ (the model's view ✓) — never at the write ✓ (the log keeps the full
output ✓ — the record is complete ✓).

- A JSON tool result (the shell envelope ✓) → its long text fields are
  truncated **in place** ✓ (the envelope stays valid JSON ✓ — the exit code
  survives ✓).
- A plain-text result → the same cap ✓.
- **The head AND the tail survive** ✓ (not opencode's head-only ✓): the
  head is the file's beginning ✓ and the tail carries the shell's ERRORS
  and its in-band **spill marker** ✓ (the "full output: <path>" line lives
  at the END ✓ — a head-only cut would drop the recovery path ✓).

The compaction remains the second line of defence (it works — the operator's
live test compacted 159K → a checkpoint ✓). The window stays the catalog's
**262144** (the operator's pick ✓; `inference.max_context_tokens` overrides
✓).

---

## 6. Eliminating the conversation_history dependency

The operator: "we can eliminate any need for conversation_history".

| Reader | Today | After |
| --- | --- | --- |
| the request build | the log's fold, else the legacy fallback | **the log's fold only** — a session with no events ships an empty context |
| `listSessions` | joins `conversation_history` | the `sessions` table + the log's timestamps |
| the `history` tool | `getHistory` (the legacy table) | **the log's surface** (`getEvents` → fold → project) |

The legacy table itself stays (the rows are the operator's data — **never
deleted without an explicit instruction**), but nothing reads it.

---

## 7. The test seams (pure logic, no TUI)

| Piece | Test |
| --- | --- |
| `tool_output.h` (the truncation) | `tests/test_tool_output.cpp` — the JSON-envelope path, the plain-text path, the line cap, the marker |
| the title column + `renameSession` + `listSessions` | `tests/test_context_manager.cpp` (the existing scratch-DB harness) — rename, the untitled label, the ordering, no legacy join |
| `eraseSession`'s cascade | the same harness — the typed log's rows are gone |
| the export (md + json) | the same harness — the markdown shape, the JSON shape, the surface == what the model saw |
| the settle notice's wording | `tests/test_settle_route.cpp` (the pure routing rule) — a notice is not a steer |

The UI (the picker keys, the row flip) is verified by the **live test** (the
fake-server rig under tmux) — no TUI unit tests exist by policy.

---

## 8. Risks

- **The picker gains keys** → a key collision with the app's registered keys.
  The picker never registers keys (the collision-erase class); the app's
  handlers check `g_activePicker` first. The new row keys must be handled in
  `PickerDialog::on_event` (the dialog's own event path), not registered on the
  app. ✓ SHIPPED that way ✓.
- **The rename dialog** needs the focus dance (the app's `Input` loses focus;
  the dialog's `Input` takes it; Esc returns focus) — the picker's `on_close`
  already does this for the main input. ✓ SHIPPED ✓.
- **The export writes files** → the cwd (opencode's shape). The operator's
  repo must stay clean: the names are `session-<id>.md|.json`; add them to
  `.gitignore`. ✓ SHIPPED — the .gitignore entry is still TO DO ✓.
- **The truncation changes what the model sees** → the tool-output tests pin
  the shape; the live test confirms the model still completes its work. ✓
  SHIPPED ✓ (the projection pins it ✓).

## 8b. The defects found while building it (2026-11-13/14)

- **The settle notice read as an operator steer** → the notices carry their
  own label ✓; the launch row flips ✓. **No string matching**: the job id
  rides as DATA (the launch envelope's `job_id` ✓ → the engine's tool event
  ✓ → the UI's row map ✓) and the status rides as DATA (the registry's
  `nexus::JobSettle` ✓ → the `AgentEvent::JobSettled` ✓ → the row flip ✓).
- **The /sessions picker did not flush + replay** → fixed ✓ (the same
  `replayTranscriptForSession(id, clearFirst=true)` the `/session` path uses ✓).
- **`--resume` landed in an INTERNAL child session** (2026-11-14) → the live
  agent's spawn refusals were CORRECT behavior for a child ✓; the bug was
  that a human could resume into one ✓. The listing is ROOT-ONLY now ✓
  (opencode parity ✓ — `parentID: null` ✓): the sessions carrying the
  `subagent.depth` marker are the agent's own ✓ and never appear ✓.

---

## 9. The work order

1. **The live defects first** (the operator is testing now):
   1a. the picker's flush + replay (4.2).
   1b. the settle notice: the wording + the row flip (4.4).
2. **The substrate**: the title column, `renameSession`, `listSessions` without
   the legacy join, `eraseSession`'s cascade (3.1-3.3).
3. **The export** (md + json) + the **backup** command (3.4-3.5).
4. **The UI**: the picker's row keys + the labels, the prompt dialog, the slash
   commands (4.1, 4.3).
5. **The context mechanism**: the tool-output truncation (5).
6. **The legacy elimination**: the request build's fallback, the history tool
   (6).

Each step: TDD (RED → GREEN) → the clean gate → a live test for the UI parts.

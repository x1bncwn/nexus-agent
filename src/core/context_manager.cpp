#include "core/context_manager.h"

#include <algorithm>
#include <ctime>
#include <iostream>

#include "core/cpu_probe.hpp"

namespace nexus {

namespace {
/// Epoch milliseconds — the unit for ALL timestamps in this store (see
/// context_manager.h). Defined before every use site (the first is the
/// session-registry stamp in addMessage).
long long nowMs() {
  return static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}
}  // namespace

ContextManager::ContextManager(const std::string& dbPath,
                             const std::string& protectedSessionId)
    : dbPath_(dbPath), protectedSessionId_(protectedSessionId) {
  if (sqlite3_open(dbPath_.c_str(), &db_) != SQLITE_OK) {
    std::cerr << "ContextManager: cannot open " << dbPath_ << ": "
              << (db_ ? sqlite3_errmsg(db_) : "unknown") << std::endl;
    if (db_) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    return;
  }

  // BUSY TIMEOUT (plan C, 2026-10-22): the app runs TWO writer connections
  // on the same file (the engine's history writer + the UI-thread
  // transcript-event recorder). WAL allows one writer at a time and the
  // DEFAULT busy timeout is 0, so a colliding INSERT returned SQLITE_BUSY
  // immediately. The recorder's writes are best-effort (silently dropped),
  // which lost exactly the rows that raced engine history persistence (live
  // repro: glob's tool_end + the final reply line missing while the pane
  // painted both). A 5s ceiling makes colliding writers WAIT — the real
  // contention window is sub-millisecond, so the observable cost is nil and
  // BOTH writers (history + recorder) stop racing each other.
  sqlite3_busy_timeout(db_, 5000);

  // Single table, fixed name keyed by session id. WAL keeps agent-thread
  // writes and any future readers (e.g. session-export tools) from blocking
  // each other.
  char* err = nullptr;
  const char* ddl =
      "PRAGMA journal_mode=WAL;"
      "CREATE TABLE IF NOT EXISTS conversation_history ("
      "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "  session_id TEXT NOT NULL,"
      "  role TEXT NOT NULL,"
      "  content TEXT,"
      "  tool_call_id TEXT,"
      "  timestamp INTEGER NOT NULL"   // epoch MILLISECONDS
      ");"
      "CREATE INDEX IF NOT EXISTS idx_conversation_session_id"
      " ON conversation_history(session_id, id);"
      // Session registry: name is primary key; last_seen powers --resume
      // and /session list ordering.
      "CREATE TABLE IF NOT EXISTS sessions ("
      "  session_id TEXT PRIMARY KEY,"
      "  created_at INTEGER NOT NULL,"
      "  last_used INTEGER NOT NULL"
      ");"
      // agent_memory: cross-session sticky facts ("remember this"). Values
      // are plain text; the worker spills these into the system prompt at
      // session start so fresh turns see them without the whole history.
      "CREATE TABLE IF NOT EXISTS agent_memory ("
      "  session_scope TEXT NOT NULL,"  // e.g. "main", or "global"
      "  key TEXT NOT NULL,"
      "  value TEXT NOT NULL,"
      "  updated_at INTEGER NOT NULL,"
      "  PRIMARY KEY (session_scope, key)"
      ");"
      // transcript_events: plan C resume replay (design:
      // plans/2026-10-21-plan-c-resume-replay.md). One row per painted
      // transcript row — what the UI painters consumed, in order.
      // Payloads hold PREVIEWS (never full tool results); kind-specific
      // JSON fields. PRIMARY KEY (session_id, seq) makes replay order
      // structural.
      "CREATE TABLE IF NOT EXISTS transcript_events ("
      "  session_id TEXT NOT NULL,"
      "  seq INTEGER NOT NULL,"        // 0,1,2,... strictly chronological
      "  kind TEXT NOT NULL,"
      "  payload TEXT NOT NULL,"       // JSON object, kind-specific fields
      "  ts INTEGER NOT NULL,"         // epoch ms (ordering audit only)
      "  PRIMARY KEY (session_id, seq)"
      ");"
      // session_events: THE TYPED SESSION LOG (Phase 2, 2026-11-12). The
      // session's durable record: one row per event, append-only, the seqs
      // contiguous per session (dsh's SessionSeq). The model's context is a
      // FOLD over this log (the surface); conversation_history stays the
      // legacy table (the backfill's source) until the readers move over.
      "CREATE TABLE IF NOT EXISTS session_events ("
      "  session_id TEXT NOT NULL,"
      "  seq INTEGER NOT NULL,"          // 0,1,2,... contiguous per session
      "  type TEXT NOT NULL,"             // the vocabulary (user/message, ...)
      "  data TEXT NOT NULL,"             // JSON: the kind-specific payload
      "  ts INTEGER NOT NULL,"            // epoch ms (ordering audit only)
      "  PRIMARY KEY (session_id, seq)"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_session_events_type"
      " ON session_events(session_id, type);"
      // compactions: the durable context checkpoint (design:
      // plans/2026-10-25-memory-system-fixes.md). One row per COMPLETED
      // compaction, append-only; latest rowid wins. `covers_id` is the
      // max conversation_history id the summary replaces — covered rows
      // are excluded at request-build (projection), never deleted.
      "CREATE TABLE IF NOT EXISTS compactions ("
      "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "  session_id TEXT NOT NULL,"
      "  summary TEXT NOT NULL,"
      "  covers_id INTEGER NOT NULL,"
      "  tokens_before INTEGER NOT NULL,"
      "  tokens_after INTEGER NOT NULL,"
      "  created_at INTEGER NOT NULL"  // epoch ms
      ");";
  if (sqlite3_exec(db_, ddl, nullptr, nullptr, &err) != SQLITE_OK) {
    std::cerr << "ContextManager: schema init failed: "
              << (err ? err : "?") << std::endl;
    sqlite3_free(err);
  }
  // THE TITLE COLUMN (2026-11-13): the session's human-readable title ✓
  // (the id never changes ✓ — opencode parity ✓). The migration is
  // idempotent ✓: the column is added only when it is missing ✓ (the DDL
  // above runs on EVERY open ✓).
  {
    bool hasTitle = false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA table_info(sessions);", -1, &stmt,
                           nullptr) == SQLITE_OK) {
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* name = sqlite3_column_text(stmt, 1);
        if (name && std::string(reinterpret_cast<const char*>(name)) == "title")
          hasTitle = true;
      }
      sqlite3_finalize(stmt);
    }
    if (!hasTitle) {
      char* alerr = nullptr;
      if (sqlite3_exec(db_, "ALTER TABLE sessions ADD COLUMN title TEXT;",
                       nullptr, nullptr, &alerr) != SQLITE_OK) {
        std::cerr << "ContextManager: the title column migration failed: "
                  << (alerr ? alerr : "?") << std::endl;
        sqlite3_free(alerr);
      }
    }
  }
}

ContextManager::~ContextManager() {
  if (db_) sqlite3_close(db_);
}

long long ContextManager::addMessage(const std::string& sessionId, Message msg) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return 0;
  if (msg.timestamp == 0) {
    msg.timestamp = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
  }
  const char* sql =
      "INSERT INTO conversation_history"
      " (session_id, role, content, tool_call_id, timestamp)"
      " VALUES (?, ?, ?, ?, ?);";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return 0;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, msg.role.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, msg.content.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, msg.tool_call_id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 5, msg.timestamp);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  // The row id (the compaction's covers_id must name a REAL row): the
  // caller maps the in-memory conversation onto it.
  const long long rowId = sqlite3_last_insert_rowid(db_);

  /// Session-registry stamp (plan C, 2026-10-22): a session becomes
  /// listable/resumable when it gains REAL content — its first history
  /// row. The constructor's blanket stamp was removed (1c5e2d5: the
  /// auto-created EMPTY session stole --resume's most-recent slot), but
  /// that left no-flag boots invisible to --resume and /sessions forever
  /// (live e2e: round A recorded events into a session --resume could
  /// never find, so round B replayed a days-old session instead). Inline
  /// upsert — dbMutex_ is already held here and touchSession() re-locks.
  const char* touchSql =
      "INSERT INTO sessions (session_id, created_at, last_used)"
      " VALUES (?, ?, ?)"
      " ON CONFLICT(session_id) DO UPDATE SET last_used = excluded.last_used;";
  if (sqlite3_prepare_v2(db_, touchSql, -1, &stmt, nullptr) == SQLITE_OK) {
    long long now = nowMs();
    sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now);
    sqlite3_bind_int64(stmt, 3, now);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
  return rowId;
}

namespace {
// Shared row-mapper for the two history queries below. Columns must be
// selected in this order: id, role, content, tool_call_id, timestamp.
Message mapRow(sqlite3_stmt* stmt) {
  Message m;
  m.id = sqlite3_column_int64(stmt, 0);
  const unsigned char* role = sqlite3_column_text(stmt, 1);
  if (role) m.role = reinterpret_cast<const char*>(role);  // NULL role → ""
  if (sqlite3_column_text(stmt, 2))
    m.content = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
  if (sqlite3_column_text(stmt, 3))
    m.tool_call_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
  m.timestamp = sqlite3_column_int64(stmt, 4);
  return m;
}
}  // namespace

std::vector<Message> ContextManager::getHistory(const std::string& sessionId,
                                                int limit) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<Message> history;
  if (!db_ || limit <= 0) return history;
  // Most-recent N, oldest-first for chronological display: select by
  // `id DESC LIMIT ?` (autoincrement PK — stable tiebreaker for equal
  // timestamps), then reverse in C++. Do NOT switch to
  // `ORDER BY timestamp ASC LIMIT ?` — that returns the OLDEST N forever
  // once a session grows past `limit`, starving the model of recent
  // context.
  const char* sql =
      "SELECT id, role, content, tool_call_id, timestamp"
      " FROM conversation_history WHERE session_id = ?"
      " ORDER BY id DESC LIMIT ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return history;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 2, limit);
  while (sqlite3_step(stmt) == SQLITE_ROW) history.push_back(mapRow(stmt));
  sqlite3_finalize(stmt);
  std::reverse(history.begin(), history.end());
  return history;
}

std::vector<Message> ContextManager::getOlderHistory(
    const std::string& sessionId, long long beforeId, int limit) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<Message> history;
  if (!db_ || beforeId < 0 || limit <= 0) return history;
  // Pages strictly older than beforeId; same DESC-then-reverse contract.
  const char* sql =
      "SELECT id, role, content, tool_call_id, timestamp"
      " FROM conversation_history WHERE session_id = ? AND id < ?"
      " ORDER BY id DESC LIMIT ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return history;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, beforeId);
  sqlite3_bind_int(stmt, 3, limit);
  while (sqlite3_step(stmt) == SQLITE_ROW) history.push_back(mapRow(stmt));
  sqlite3_finalize(stmt);
  std::reverse(history.begin(), history.end());
  return history;
}

bool ContextManager::backupDatabase(const std::string& outPath) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return false;
  // Online backup API: page-consistent snapshot even while other threads
  // write. A plain file copy of a WAL db can capture torn state.
  sqlite3* dest = nullptr;
  if (sqlite3_open(outPath.c_str(), &dest) != SQLITE_OK) {
    std::cerr << "backupDatabase: cannot open destination " << outPath
              << std::endl;
    if (dest) sqlite3_close(dest);
    return false;
  }
  sqlite3_backup* bak = sqlite3_backup_init(dest, "main", db_, "main");
  bool ok = false;
  if (bak) {
    ok = sqlite3_backup_step(bak, -1) == SQLITE_DONE;
    sqlite3_backup_finish(bak);
  }
  if (!ok) std::cerr << "backupDatabase: backup failed" << std::endl;
  sqlite3_close(dest);
  return ok;
}

// ---------------------------------------------------------------------------
// agent memory: session-scoped key-value store consulted by the agent worker
// at session start and exposed to the model via the `remember` tool
// (see builtin_tools.cpp).

void ContextManager::setMemory(const std::string& sessionScope,
                               const std::string& key, const std::string& value) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return;
  const char* sql =
      "INSERT INTO agent_memory (session_scope, key, value, updated_at)"
      " VALUES (?, ?, ?, ?)"
      " ON CONFLICT(session_scope, key) DO UPDATE SET"
      "  value=excluded.value, updated_at=excluded.updated_at;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(stmt, 1, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, key.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, value.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, nowMs());
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

std::vector<ContextManager::MemoryEntry> ContextManager::listMemories(
    const std::string& sessionScope, int limit) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<MemoryEntry> out;
  if (!db_) return out;
  const char* sql =
      "SELECT key, value, updated_at FROM agent_memory"
      " WHERE session_scope = ? ORDER BY updated_at DESC LIMIT ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
  sqlite3_bind_text(stmt, 1, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 2, limit);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    MemoryEntry e;
    e.key = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    const unsigned char* v = sqlite3_column_text(stmt, 1);
    if (v) e.value = reinterpret_cast<const char*>(v);
    e.updatedAt = sqlite3_column_int64(stmt, 2);
    out.push_back(std::move(e));
  }
  sqlite3_finalize(stmt);
  return out;
}

bool ContextManager::getMemory(const std::string& sessionScope,
                               const std::string& key, MemoryEntry* out) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || !out) return false;
  const char* sql =
      "SELECT value, updated_at FROM agent_memory"
      " WHERE session_scope = ? AND key = ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(stmt, 1, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, key.c_str(), -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    found = true;
    out->key = key;
    const unsigned char* v = sqlite3_column_text(stmt, 0);
    if (v) out->value = reinterpret_cast<const char*>(v);
    out->updatedAt = sqlite3_column_int64(stmt, 1);
  }
  sqlite3_finalize(stmt);
  return found;
}

bool ContextManager::deleteMemory(const std::string& sessionScope,
                                  const std::string& key) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return false;
  const char* sql =
      "DELETE FROM agent_memory WHERE session_scope = ? AND key = ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(stmt, 1, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, key.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(stmt);
  int changes = sqlite3_changes(db_);
  sqlite3_finalize(stmt);
  return changes > 0;
}

std::vector<ContextManager::SessionInfo> ContextManager::listSessions() {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<SessionInfo> out;
  if (!db_) return out;
  // THE SOURCES (2026-11-13): the registry table + the TYPED LOG + the
  // transcript ✓ — the legacy conversation_history table is NOT joined ✓
  // (it is no longer written ✓ and nothing may depend on it ✓).
  //
  // The UNION covers the sessions that exist only in the log (a session
  // switched to before any turn landed ✓) and the pre-log sessions (their
  // transcript rows ✓) — every session stays reachable from the picker ✓.
  const char* sql =
      "WITH ids AS ("
      "  SELECT session_id FROM sessions"
      "  UNION SELECT session_id FROM session_events"
      "  UNION SELECT session_id FROM transcript_events"
      ") "
      "SELECT i.session_id, IFNULL(r.title, ''),"
      " MAX(IFNULL(r.last_used, 0), IFNULL(e.ts, 0), IFNULL(t.ts, 0)) AS latest"
      " FROM ids i"
      " LEFT JOIN sessions r ON r.session_id = i.session_id"
      " LEFT JOIN (SELECT session_id, MAX(ts) AS ts"
      "           FROM session_events GROUP BY session_id) e"
      "   ON e.session_id = i.session_id"
      " LEFT JOIN (SELECT session_id, MAX(ts) AS ts"
      "           FROM transcript_events GROUP BY session_id) t"
      "   ON t.session_id = i.session_id"
      // THE INTERNAL CHILD SESSIONS ARE HIDDEN ✓ (opencode parity: the
      // session list is ROOT-ONLY ✓ — `parentID: null` ✓). A subagent's
      // child session carries the `subagent.depth` marker ✓ — it is the
      // agent's own workspace ✓, never the operator's ✓.
      //
      // The live defect (2026-11-14): --resume picks the most-recently-
      // used session ✓ — and a child session was the most recent ✓ — so
      // the operator's agent RESUMED INTO A CHILD ✓, whose depth marker
      // (1 ✓) then refused every subagent spawn (childDepth 2 > max 1 ✓).
      " WHERE i.session_id NOT IN (SELECT session_scope FROM agent_memory"
      "                             WHERE key = 'subagent.depth')"
      " GROUP BY i.session_id"
      " ORDER BY latest DESC, i.session_id DESC;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    SessionInfo info;
    const unsigned char* id = sqlite3_column_text(stmt, 0);
    const unsigned char* title = sqlite3_column_text(stmt, 1);
    info.id = id ? reinterpret_cast<const char*>(id) : "";
    info.title = title ? reinterpret_cast<const char*>(title) : "";
    info.lastUsed = sqlite3_column_int64(stmt, 2);
    out.emplace_back(std::move(info));
  }
  sqlite3_finalize(stmt);
  return out;
}

bool ContextManager::renameSession(const std::string& sessionId,
                                   const std::string& title) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || sessionId.empty()) return false;
  // The rename touches the TITLE ONLY ✓ — the id never changes ✓
  // (opencode parity ✓).
  sqlite3_stmt* stmt = nullptr;
  const char* sql =
      "UPDATE sessions SET title = ? WHERE session_id = ?;";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(stmt);
  const bool changed = sqlite3_changes(db_) > 0;
  sqlite3_finalize(stmt);
  return changed;
}

std::string ContextManager::sessionTitle(const std::string& sessionId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return std::string();
  sqlite3_stmt* stmt = nullptr;
  const char* sql = "SELECT IFNULL(title, '') FROM sessions WHERE session_id = ?;";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return std::string();
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  std::string title;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const unsigned char* t = sqlite3_column_text(stmt, 0);
    if (t) title = reinterpret_cast<const char*>(t);
  }
  sqlite3_finalize(stmt);
  return title;
}

bool ContextManager::eraseSession(const std::string& sessionId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return false;
  // Defense-in-depth: never destroy the session the caller flagged as the
  // live one. The UI also guards this, but the persistence layer must not
  // be able to orphan an in-flight agent even if a caller forgets to.
  if (!protectedSessionId_.empty() && sessionId == protectedSessionId_) {
    return false;
  }
  const char* sql1 = "DELETE FROM conversation_history WHERE session_id = ?;";
  const char* sql2 = "DELETE FROM agent_memory WHERE session_scope = ?;";
  const char* sql3 = "DELETE FROM sessions WHERE session_id = ?;";
  // transcript_events cascade with the rest (plan C: a deleted session's
  // replay rows must not linger as ghosts).
  const char* sql4 = "DELETE FROM transcript_events WHERE session_id = ?;";
  const char* sql5 = "DELETE FROM compactions WHERE session_id = ?;";
  // THE TYPED LOG (2026-11-13): the log IS the record ✓ — a deleted
  // session must leave NO ghost context behind ✓ (its events would still
  // fold into a surface ✓).
  const char* sql6 = "DELETE FROM session_events WHERE session_id = ?;";
  sqlite3_stmt* stmt = nullptr;

  bool any = false;
  for (const char* sql : {sql1, sql2, sql3, sql4, sql5, sql6}) {
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) continue;
    sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    if (sqlite3_changes(db_) > 0) any = true;
    sqlite3_finalize(stmt);
    stmt = nullptr;
  }
  return any;
}

void ContextManager::touchSession(const std::string& sessionId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return;
  const char* sql =
      "INSERT INTO sessions (session_id, created_at, last_used)"
      " VALUES (?, ?, ?)"
      " ON CONFLICT(session_id) DO UPDATE SET last_used = excluded.last_used;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
  long long now = nowMs();
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, now);
  sqlite3_bind_int64(stmt, 3, now);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

void ContextManager::recordTranscriptEvent(const std::string& sessionId,
                                            const std::string& kind,
                                            const std::string& jsonPayload) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return;
  // seq = MAX(seq)+1 under the same lock as the INSERT: the UI thread is
  // the only writer, but the mutex makes the read-modify-write atomic
  // against any future second writer.
  const char* seqSql =
      "SELECT COALESCE(MAX(seq), -1) + 1 FROM transcript_events"
      " WHERE session_id = ?;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, seqSql, -1, &stmt, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  long long seq = 0;
  if (sqlite3_step(stmt) == SQLITE_ROW) seq = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);

  const char* insSql =
      "INSERT INTO transcript_events (session_id, seq, kind, payload, ts)"
      " VALUES (?, ?, ?, ?, ?);";
  if (sqlite3_prepare_v2(db_, insSql, -1, &stmt, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, seq);
  sqlite3_bind_text(stmt, 3, kind.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, jsonPayload.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 5, nowMs());
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

std::vector<ContextManager::TranscriptEvent>
ContextManager::getTranscriptEvents(const std::string& sessionId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<TranscriptEvent> out;
  if (!db_) return out;
  const char* sql =
      "SELECT seq, kind, payload, ts FROM transcript_events"
      " WHERE session_id = ? ORDER BY seq ASC;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    TranscriptEvent ev;
    ev.seq = sqlite3_column_int64(stmt, 0);
    const unsigned char* k = sqlite3_column_text(stmt, 1);
    const unsigned char* p = sqlite3_column_text(stmt, 2);
    ev.kind = k ? reinterpret_cast<const char*>(k) : "";
    ev.payload = p ? reinterpret_cast<const char*>(p) : "";
    ev.ts = sqlite3_column_int64(stmt, 3);
    out.push_back(std::move(ev));
  }
  sqlite3_finalize(stmt);
  return out;
}

bool ContextManager::recordCompaction(const std::string& sessionId,
                                      const std::string& summary,
                                      long long coversId,
                                      long long tokensBefore,
                                      long long tokensAfter) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || sessionId.empty()) return false;
  const char* sql =
      "INSERT INTO compactions"
      " (session_id, summary, covers_id, tokens_before, tokens_after,"
      "  created_at)"
      " VALUES (?, ?, ?, ?, ?, ?);";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, summary.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 3, coversId);
  sqlite3_bind_int64(stmt, 4, tokensBefore);
  sqlite3_bind_int64(stmt, 5, tokensAfter);
  sqlite3_bind_int64(stmt, 6, nowMs());
  const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

// The typed session log's append (Phase 2, 2026-11-12). The seq is the
// next contiguous number for the session, allocated under the DB lock —
// two writers on one session (the documented 2-writer posture: this agent
// + the MCP serve host) therefore never get the same seq.
long long ContextManager::appendEvent(const std::string& sessionId,
                                      const std::string& type,
                                      const std::string& dataJson) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || sessionId.empty()) return 0;
  const long long ts = nowMs();
  // THE NEXT SEQ: cached per session — the allocation happens ONCE per
  // session, not once per event (the probe: the MAX(seq) query cost 633 us
  // per event ✗ — it is a WAL read on the dispatch loop's thread).
  //
  // Another writer on the same session (the documented 2-writer posture)
  // can still take a seq: the INSERT's PRIMARY KEY conflict is the
  // backstop — the conflict path re-reads the max and retries once ✓.
  long long seq = -1;
  const auto cached = nextSeq_.find(sessionId);
  if (cached != nextSeq_.end()) {
    seq = cached->second;
  } else if (!readNextSeq(sessionId, seq)) {
    return 0;
  }
  {
    cpu_probe::ScopeProbe probe("log_append_insert");
    if (!insertEvent(sessionId, seq, type, dataJson, ts)) {
      // The conflict (another writer took the seq) or a failure: re-read
      // the max and try once more.
      if (!readNextSeq(sessionId, seq)) return 0;
      if (!insertEvent(sessionId, seq, type, dataJson, ts)) return 0;
    }
  }
  nextSeq_[sessionId] = seq + 1;
  // NO session touch here: the history's own writes already move the
  // session's recency (addMessage's inline upsert ✓), and a second write
  // per event cost another fsync (the probe: 2.0 ms ✗).
  return seq;
}

bool ContextManager::readNextSeq(const std::string& sessionId, long long& seq) {
  sqlite3_stmt* stmt = nullptr;
  const char* sql =
      "SELECT COALESCE(MAX(seq), -1) + 1 FROM session_events WHERE session_id = ?;";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  bool ok = false;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    seq = sqlite3_column_int64(stmt, 0);
    ok = true;
  }
  sqlite3_finalize(stmt);
  return ok;
}

bool ContextManager::insertEvent(const std::string& sessionId, long long seq,
                                 const std::string& type,
                                 const std::string& dataJson, long long ts) {
  sqlite3_stmt* stmt = nullptr;
  const char* sql =
      "INSERT INTO session_events (session_id, seq, type, data, ts)"
      " VALUES (?, ?, ?, ?, ?);";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, seq);
  sqlite3_bind_text(stmt, 3, type.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, dataJson.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 5, ts);
  const int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE;
}

std::vector<SessionEvent> ContextManager::getEvents(const std::string& sessionId,
                                                     long long fromSeq,
                                                     int limit) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<SessionEvent> out;
  if (!db_) return out;
  sqlite3_stmt* stmt = nullptr;
  const char* sql =
      "SELECT seq, type, data, ts FROM session_events"
      " WHERE session_id = ? AND seq >= ? ORDER BY seq ASC";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, fromSeq);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    if (limit > 0 && static_cast<int>(out.size()) >= limit) break;
    SessionEvent ev;
    ev.seq = sqlite3_column_int64(stmt, 0);
    const unsigned char* t = sqlite3_column_text(stmt, 1);
    ev.type = t ? reinterpret_cast<const char*>(t) : "";
    const unsigned char* d = sqlite3_column_text(stmt, 2);
    ev.data = d ? reinterpret_cast<const char*>(d) : "";
    ev.ts = sqlite3_column_int64(stmt, 3);
    out.push_back(std::move(ev));
  }
  sqlite3_finalize(stmt);
  return out;
}

bool ContextManager::hasEventType(const std::string& sessionId,
                                  const std::string& type) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return false;
  sqlite3_stmt* stmt = nullptr;
  const char* sql =
      "SELECT 1 FROM session_events WHERE session_id = ? AND type = ? LIMIT 1;";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, type.c_str(), -1, SQLITE_TRANSIENT);
  const bool found = sqlite3_step(stmt) == SQLITE_ROW;
  sqlite3_finalize(stmt);
  return found;
}

void ContextManager::eraseSessionEvents(const std::string& sessionId) {  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return;
  sqlite3_stmt* stmt = nullptr;
  const char* sql = "DELETE FROM session_events WHERE session_id = ?;";
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
}

bool ContextManager::latestCompaction(const std::string& sessionId,
                                      CompactionRow& out) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return false;
  const char* sql =
      "SELECT covers_id, summary, tokens_before, tokens_after, created_at"
      " FROM compactions WHERE session_id = ?"
      " ORDER BY id DESC LIMIT 1;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    found = true;
    out.coversId = sqlite3_column_int64(stmt, 0);
    const unsigned char* s = sqlite3_column_text(stmt, 1);
    out.summary = s ? reinterpret_cast<const char*>(s) : "";
    out.tokensBefore = sqlite3_column_int64(stmt, 2);
    out.tokensAfter = sqlite3_column_int64(stmt, 3);
    out.createdAt = sqlite3_column_int64(stmt, 4);
  }
  sqlite3_finalize(stmt);
  return found;
}

long long ContextManager::lastUserPromptRowId(const std::string& sessionId) {
  // The CURRENT turn's opening prompt: the newest user row whose content is
  // a real prompt (tool-result rows are user-role by engine convention and
  // are excluded). Everything strictly below this id is the completed-turn
  // prefix a forked child may inherit.
  const char* sql =
      "SELECT MAX(id) FROM conversation_history "
      "WHERE session_id = ?1 AND role = 'user' "
      "  AND (content IS NULL OR substr(content, 1, 13) <> 'Tool results:')";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  long long id = -1;
  if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL)
    id = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return id;
}

long long ContextManager::copyHistoryToSession(const std::string& from,
                                                const std::string& to,
                                                long long beforeExclusive) {
  // One INSERT ... SELECT — a single implicit transaction, so the child's
  // seed is a consistent snapshot of the parent prefix (dsh plans wording:
  // "parent's history copied via INSERT ... SELECT up to the last complete
  // turn"). tool_call_id stays NULL: it is request-scoped and the child's
  // tool loop mints its own.
  const char* sql =
      "INSERT INTO conversation_history (session_id, role, content, timestamp) "
      "SELECT ?1, role, content, timestamp FROM conversation_history "
      "WHERE session_id = ?2 AND id < ?3";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, to.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, from.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 3, beforeExclusive);
  long long copied = -1;
  if (sqlite3_step(stmt) == SQLITE_DONE)
    copied = sqlite3_changes64(db_);
  else
    std::cerr << "copyHistoryToSession failed: " << sqlite3_errmsg(db_)
              << std::endl;
  sqlite3_finalize(stmt);
  return copied;
}

}  // namespace nexus

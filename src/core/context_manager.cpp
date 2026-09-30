#include "core/context_manager.h"

#include <algorithm>
#include <ctime>
#include <iostream>

namespace nexus {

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
      ");";
  if (sqlite3_exec(db_, ddl, nullptr, nullptr, &err) != SQLITE_OK) {
    std::cerr << "ContextManager: schema init failed: "
              << (err ? err : "?") << std::endl;
    sqlite3_free(err);
  }
}

ContextManager::~ContextManager() {
  if (db_) sqlite3_close(db_);
}

void ContextManager::addMessage(const std::string& sessionId, Message msg) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return;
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
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(stmt, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, msg.role.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, msg.content.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, msg.tool_call_id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 5, msg.timestamp);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);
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

namespace {
long long nowMs() {
  return static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}
}  // namespace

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

std::vector<std::pair<std::string, long long>> ContextManager::listSessions() {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<std::pair<std::string, long long>> out;
  if (!db_) return out;
  // Sessions that have history PLUS rows in the sessions table that have no
  // history yet (...from a session switch before any turn landed).
  const char* sql =
      "SELECT s.session_id, MAX(s.last_used, IFNULL(h.ts, 0)) AS latest"
      " FROM sessions s"
      " LEFT JOIN (SELECT session_id, MAX(timestamp) AS ts"
      "           FROM conversation_history GROUP BY session_id) h"
      "   ON h.session_id = s.session_id"
      " GROUP BY s.session_id"
      " ORDER BY latest DESC;";
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    std::string id =
        reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    long long ts = sqlite3_column_int64(stmt, 1);
    out.emplace_back(std::move(id), ts);
  }
  sqlite3_finalize(stmt);
  return out;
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
  sqlite3_stmt* stmt = nullptr;

  bool any = false;
  for (const char* sql : {sql1, sql2, sql3}) {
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

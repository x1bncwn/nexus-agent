#include "core/context_manager.h"

#include <openssl/sha.h>

#include "core/json_util.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <sstream>

#include "core/memory_sketch.h"
#include "core/context_compaction.h"  // estimateTokens (the planner's)

#include <algorithm>
#include <ctime>
#include <iostream>

#include "core/cpu_probe.hpp"

namespace nexus {

namespace {

/// Read a BLOB column with its LENGTH ✓ (a sketch's bytes contain NULs ✓ —
/// reading them as a NUL-terminated string truncates the vector ✓).
std::string columnBlob(sqlite3_stmt* st, int index) {
  const void* blob = sqlite3_column_blob(st, index);
  const int bytes = sqlite3_column_bytes(st, index);
  if (!blob || bytes <= 0) return std::string();
  return std::string(static_cast<const char*>(blob), (std::size_t)bytes);
}

/// Epoch milliseconds — the unit for ALL timestamps in this store (see
/// context_manager.h). Defined before every use site (the first is the
/// session-registry stamp in addMessage).
long long nowMs() {
  return static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

/// TRUE when `table` carries a column named `column` ✓ (the migration gate ✓).
bool hasColumn(sqlite3* db, const char* table, const char* column) {
  bool found = false;
  sqlite3_stmt* stmt = nullptr;
  const std::string sql = std::string("PRAGMA table_info(") + table + ");";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const unsigned char* name = sqlite3_column_text(stmt, 1);
      if (name && std::string(reinterpret_cast<const char*>(name)) == column)
        found = true;
    }
    sqlite3_finalize(stmt);
  }
  return found;
}

/// ADD a column when it is missing ✓ — the idempotent migration ✓ (the
/// schema DDL runs on EVERY open ✓, so the migration does too ✓). `what`
/// names the migration in the failure message ✓.
bool addColumnIfMissing(sqlite3* db, const char* table, const char* column,
                        const char* decl, const char* what) {
  if (!db) return false;
  if (hasColumn(db, table, column)) return true;
  char* err = nullptr;
  const std::string sql = std::string("ALTER TABLE ") + table + " ADD COLUMN " +
                          column + " " + decl + ";";
  if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
    std::cerr << "ContextManager: the " << what << " column migration failed: "
              << (err ? err : "?") << std::endl;
    sqlite3_free(err);
    return false;
  }
  std::cerr << "ContextManager: migrated " << table << "." << column
            << " (the column was missing)" << std::endl;
  return true;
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
      // memory_record: the RECORD STORE (the 2026-11-16 phase 4 ✓ — the
      // spec §4 ✓ — REA's shape ✓). A record is content-addressed ✓, its
      // payload is FROZEN ✓ (a change appends a REVISION ✓ — the chain ✓),
      // and the sketch column is the INDEX ✓ (§4a ✓).
      "CREATE TABLE IF NOT EXISTS memory_record ("
      "  id TEXT PRIMARY KEY,"          // "ev_" + the sha256 of the content ✓
      "  scope TEXT NOT NULL,"          // the session scope ✓
      "  fact TEXT NOT NULL,"           // the fact text ✓
      "  provenance TEXT NOT NULL,"     // operator / model / distill ✓
      "  confidence REAL NOT NULL DEFAULT 0,"
      "  status TEXT NOT NULL DEFAULT 'open',"
      "  created_at INTEGER NOT NULL,"
      "  updated_at INTEGER NOT NULL,"
      "  prev_digest TEXT,"             // the revision chain ✓
      "  payload TEXT NOT NULL DEFAULT '',"  // the frozen payload ✓
      "  sketch BLOB"                   // the INDEX ✓ (the spec §4a ✓ — the
      ");"                             // sketch column lives on the record ✓
      // memory_band: the BANDED INDEX ✓ (the spec §4a ✓) — the band rows
      // point at the records ✓ (the sketch column lives on the record ✓).
      "CREATE TABLE IF NOT EXISTS memory_band ("
      "  band INTEGER NOT NULL,"
      "  bucket INTEGER NOT NULL,"
      "  memory_id TEXT NOT NULL,"
      "  PRIMARY KEY(band, bucket, memory_id)"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_memory_record_scope"
      " ON memory_record(scope);"
      // THE BAND INDEX (G8 ✓ — the 2026-12-25 audit): no path existed to
      // find a record's band rows by id ✓ — the delete primitive (and any
      // orphan audit) sweeps memory_band(memory_id) ✓.
      "CREATE INDEX IF NOT EXISTS idx_memory_band_memory_id"
      " ON memory_band(memory_id);"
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
  addColumnIfMissing(db_, "sessions", "title", "TEXT", "sessions.title");

  // THE SKETCH COLUMN (2026-11-18 — the LIVE defect ✓): the memory_record
  // CREATE TABLE above carries it ✓, but `CREATE TABLE IF NOT EXISTS` never
  // ALTERS an existing table ✓ — so a DB created before the column existed
  // keeps the old shape ✓ and EVERY record write fails ✓ ("no such column:
  // sketch" ✓), SILENTLY ✓ (the INSERT's result was never checked ✓). The
  // live production DB's memory store was EMPTY ✓ while the capture logged
  // "distilled 6 record(s)" ✓ and memory_band collected 296 ORPHAN band
  // rows ✓. The fresh-DB tests could never see it ✓ (a false green ✓).
  // The migration is ADDITIVE ✓ (a nullable column ✓ — no row is touched ✓)
  // and idempotent ✓.
  addColumnIfMissing(db_, "memory_record", "sketch", "BLOB",
                     "memory_record.sketch");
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


// ===== THE MEMORY RECORD STORE (the 2026-11-16 phase 4, task 2 ✓) =====

namespace {

/// The content id ✓ — "ev_" + the sha256 of the fact ✓ (the spec §4 ✓).
std::string memoryRecordId(const std::string& fact) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(fact.data()), fact.size(),
         digest);
  static const char* kHex = "0123456789abcdef";
  std::string out = "ev_";
  out.reserve(3 + SHA256_DIGEST_LENGTH * 2);
  for (unsigned char c : digest) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0x0F]);
  }
  return out;
}

/// The sketch's shape ✓ (the banded index's parameters ✓ — the spec §4a ✓).
constexpr std::size_t kMemorySketchEntries = 64;
// THE BAND SHAPE ✓ — k×L ✓ (the spec §4a ✓): 8 bands of 4 projections ✓
// (32 projections over the vector ✓). The shape is tuned for RECALL ✓: the
// collision probability for two records with cosine s is 1-(1-s^L)^k ✓ —
// 95% at the 0.75 merge threshold ✓ (s=0.75 ✓) and 98% at s=0.8 ✓ — while
// a DISJOINT pair (s < 0.2 ✓) collides in under 1% of the bands ✓ (the
// cosine still scores every candidate ✓, so a false candidate is harmless ✓
// — a MISS is not ✓).
constexpr int kMemoryBands = 8;
constexpr int kMemoryBandRows = 4;
/// The merge threshold ✓ — a candidate at or above it MERGES ✓ (the
/// revision chain ✓); below it the record stands alone ✓.
constexpr double kMemoryMergeThreshold = 0.75;
/// The selection's floor ✓ — a candidate below it is noise ✓ (the band
/// lookup can offer a false candidate ✓ — a disjoint record that happened
/// to collide in a bucket ✓ — and the cosine rejects it ✓).
constexpr double kMemorySelectThreshold = 0.15;

/// Is this KV key the agent's INTERNAL bookkeeping ✓ (not an operator fact
/// ✓)? The usage counters ✓, the subagent's state ✓, the seed's ledger ✓
/// and the condense state ✓ (G1 Task 2 — the scheduling watermarks ✓) are
/// the agent's own state ✓ — they are NOT facts ✓ and they must
/// never ride the injection ✓ (the live test's wart ✓: the usage counters
/// shipped to the model as "the operator's explicit facts" ✓ ✗).
bool isInternalMemoryKey(const std::string& key) {
  return key.rfind("usage.", 0) == 0 || key.rfind("subagent.", 0) == 0 ||
         key.rfind("seed.", 0) == 0 || key.rfind("condense.", 0) == 0;
}

}  // namespace

std::string ContextManager::rememberRecord(const std::string& sessionScope,
                                           const std::string& fact,
                                           const std::string& provenance,
                                           const std::string& payload,
                                           double confidence,
                                           const std::string& status) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return std::string();
  // AN EMPTY FACT IS REFUSED ✓ — its sketch would be empty ✓ and every
  // empty record would share every bucket ✓ (a degenerate cluster ✓ that
  // buys nothing ✓).
  if (fact.find_first_not_of(" \t\r\n") == std::string::npos)
    return std::string();
  const std::string id = memoryRecordId(fact);
  // THE FROZEN RULE: the same content = the same id — the row is NEVER
  // rewritten in place (a change appends a REVISION).
  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT 1 FROM memory_record WHERE id = ? LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
      const bool exists = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
      if (exists) return id;
    }
  }
  const auto sketch = nexus::sketchVector(fact, kMemorySketchEntries);
  const auto buckets =
      nexus::bandBuckets(sketch, kMemoryBands, kMemoryBandRows);
  // THE BANDED LOOKUP (the spec §4a — never a scan): the band rows point
  // at the candidates.
  std::string prevDigest;
  double best = 0.0;
  for (const auto& cand : bandCandidates(sessionScope, buckets)) {
    // The STORED sketch scores the candidate (the record's payload is
    // frozen, so the stored sketch can never drift from the fact).
    const double sim = nexus::sketchSimilarity(sketch, cand.sketch);
    if (sim > best) {
      best = sim;
      prevDigest = cand.id;
    }
  }
  if (best < kMemoryMergeThreshold) prevDigest.clear();  // its own chain
  const long long now = nowMs();
  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "INSERT OR REPLACE INTO memory_record (id, scope,"
                           " fact, provenance, confidence, status,"
                           " created_at, updated_at, prev_digest, payload,"
                           " sketch) VALUES (?,?,?,?,?,?,?,?,?,?,?);",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 3, fact.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 4, provenance.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_double(st, 5, confidence);
      sqlite3_bind_text(st, 6, status.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 7, now);
      sqlite3_bind_int64(st, 8, now);
      sqlite3_bind_text(st, 9, prevDigest.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 10, payload.c_str(), -1, SQLITE_TRANSIENT);
      const std::string blob = nexus::encodeSketch(sketch);
      sqlite3_bind_blob(st, 11, blob.data(), (int)blob.size(),
                        SQLITE_TRANSIENT);
      // THE WRITE'S RESULT IS CHECKED ✓ (2026-11-18 ✓ — the live defect ✓):
      // a swallowed INSERT failure is how the production DB's memory store
      // stayed EMPTY ✓ while the capture logged "distilled 6 record(s)" ✓
      // — the caller got a valid-looking id ✓ for a row that never
      // existed ✓. A failed write returns an EMPTY id ✓ (the caller knows ✓).
      const int rc = sqlite3_step(st);
      if (rc != SQLITE_DONE) {
        std::cerr << "ContextManager: the memory_record insert failed: "
                  << sqlite3_errmsg(db_) << std::endl;
        sqlite3_finalize(st);
        return std::string();
      }
      sqlite3_finalize(st);
    }
  }
  for (const auto& b : buckets) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "INSERT OR IGNORE INTO memory_band (band, bucket,"
                           " memory_id) VALUES (?,?,?);",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, b.first);
      sqlite3_bind_int64(st, 2, (long long)b.second);
      sqlite3_bind_text(st, 3, id.c_str(), -1, SQLITE_TRANSIENT);
      // The band index is the similarity lookup's input ✓ — a failed band
      // write degrades the lookup ✓ (the record still exists ✓), so it is
      // reported ✓ but does NOT fail the record ✓.
      if (sqlite3_step(st) != SQLITE_DONE) {
        std::cerr << "ContextManager: the memory_band insert failed: "
                  << sqlite3_errmsg(db_) << std::endl;
      }
      sqlite3_finalize(st);
    }
  }
  return id;
}

bool ContextManager::deleteRecord(const std::string& id) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || id.empty()) return false;
  // ONE transaction ✓: the bands FIRST, then the record ✓ — an ABSENT id
  // rolls the whole thing back ✓ (zero rows touched ✓ — a delete that
  // finds nothing changes nothing ✓); a DB failure rolls back ✓ and
  // reports false ✓. The band sweep rides the memory_id index ✓ (G8).
  if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK)
    return false;
  sqlite3_stmt* st = nullptr;
  bool failed = false;
  bool deleted = false;
  if (sqlite3_prepare_v2(db_, "DELETE FROM memory_band WHERE memory_id = ?;",
                         -1, &st, nullptr) != SQLITE_OK) {
    failed = true;
  } else {
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) != SQLITE_DONE) failed = true;
    sqlite3_finalize(st);
    st = nullptr;
  }
  if (!failed &&
      sqlite3_prepare_v2(db_, "DELETE FROM memory_record WHERE id = ?;", -1, &st,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_DONE)
      deleted = sqlite3_changes(db_) > 0;
    else
      failed = true;
    sqlite3_finalize(st);
    st = nullptr;
  } else if (!failed) {
    failed = true;
  }
  if (!failed && deleted &&
      sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK)
    return true;
  sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
  return false;
}

long long ContextManager::countRecordsCreatedSince(long long sinceMs) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_) return 0;
  sqlite3_stmt* st = nullptr;
  long long n = 0;
  if (sqlite3_prepare_v2(db_,
                         "SELECT COUNT(*) FROM memory_record"
                         " WHERE created_at > ?;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, sinceMs);
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  return n;
}

std::vector<ContextManager::MemoryRecord> ContextManager::listRecords(
    const std::string& sessionScope) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  std::vector<MemoryRecord> out;
  if (!db_) return out;
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(db_,
                         "SELECT id, fact, provenance, confidence, status,"
                         " created_at, updated_at, COALESCE(prev_digest,''),"
                         " payload, COALESCE(sketch,'') FROM memory_record"
                         " WHERE scope = ?"
                         " ORDER BY created_at ASC, id ASC;",
                         -1, &st, nullptr) != SQLITE_OK)
    return out;
  sqlite3_bind_text(st, 1, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  while (sqlite3_step(st) == SQLITE_ROW) {
    MemoryRecord r;
    r.id = (const char*)sqlite3_column_text(st, 0);
    r.fact = (const char*)sqlite3_column_text(st, 1);
    r.provenance = (const char*)sqlite3_column_text(st, 2);
    r.confidence = sqlite3_column_double(st, 3);
    r.status = (const char*)sqlite3_column_text(st, 4);
    r.createdAt = sqlite3_column_int64(st, 5);
    r.updatedAt = sqlite3_column_int64(st, 6);
    r.prevDigest = (const char*)sqlite3_column_text(st, 7);
    r.payload = (const char*)sqlite3_column_text(st, 8);
    r.sketch = nexus::decodeSketch(
          nexus::columnBlob(st, 9));
    out.push_back(std::move(r));
  }
  sqlite3_finalize(st);
  return out;
}

std::vector<ContextManager::MemoryRecord> ContextManager::listRecordHeads(
    const std::string& sessionScope) {
  const auto all = listRecords(sessionScope);
  std::vector<std::string> superseded;
  for (const auto& r : all)
    if (!r.prevDigest.empty()) superseded.push_back(r.prevDigest);
  std::vector<MemoryRecord> heads;
  for (const auto& r : all) {
    bool isHead = true;
    for (const auto& s : superseded)
      if (s == r.id) {
        isHead = false;
        break;
      }
    if (isHead) heads.push_back(r);
  }
  return heads;
}

/// The SHIPPED record line ✓ (G4 — ONE estimator source ✓): the selection
/// charge (selectRecords) and the block assembly (buildMemoryBlock) both
/// estimate THIS string ✓ — the payload never ships and never charges ✓,
/// and the age suffix is charged honestly ✓ (Task 5's line shape ✓).
static std::string memoryRecordLine(const ContextManager::MemoryRecord& r,
                                    long long nowMs) {
  long long ageDays = 0;
  if (r.updatedAt > 0) {
    const long long d = (nowMs - r.updatedAt) / (1000LL * 60LL * 60LL * 24LL);
    ageDays = d > 0 ? d : 0;  // clock skew ✓
  }
  return "- " + r.fact + " (saved " + std::to_string(ageDays) + " days ago)\n";
}

std::vector<ContextManager::MemoryRecord> ContextManager::selectRecords(
    const std::string& sessionScope, const std::string& query,
    long long tokenBudget) {
  std::vector<MemoryRecord> out;
  if (query.empty() || tokenBudget <= 0) return out;
  const auto sketch = nexus::sketchVector(query, kMemorySketchEntries);
  const auto buckets =
      nexus::bandBuckets(sketch, kMemoryBands, kMemoryBandRows);
  // THE INDEXED LOOKUP (the spec §4a — "a banded lookup retrieves candidates
  // by BUCKET, not by scanning the store"). The candidates come from the
  // band rows; the cosine scores them.
  std::vector<std::pair<double, MemoryRecord>> scored;
  std::vector<std::string> seen;
  for (const auto& cand : bandCandidates(sessionScope, buckets)) {
    if (std::find(seen.begin(), seen.end(), cand.id) != seen.end()) continue;
    seen.push_back(cand.id);
    // A superseded revision is HISTORY — the live set is the heads only.
    if (!isRecordHead(sessionScope, cand.id)) continue;
    const double sim = nexus::sketchSimilarity(sketch, cand.sketch);
    if (sim >= kMemorySelectThreshold) scored.emplace_back(sim, cand);
  }
  // BY SIMILARITY (not recency).
  std::sort(scored.begin(), scored.end(),
            [](const std::pair<double, MemoryRecord>& a,
               const std::pair<double, MemoryRecord>& b) {
              if (a.first != b.first) return a.first > b.first;
              return a.second.id < b.second.id;
            });
  // THE TOKEN BUDGET (the spec §4 — the injection stays bounded). THE
  // CHARGE IS THE SHIPPED LINE ✓ (G4 — ONE estimator ✓ — the same string
  // the block assembles ✓): the payload never ships and never charges ✓
  // (the old fact+payload double-charge could evict a record the block
  // would have shipped ✓).
  long long used = 0;
  const long long now = nowMs();
  for (const auto& sc : scored) {
    const long long tokens =
        nexus::estimateTokens(memoryRecordLine(sc.second, now));
    if (used + tokens > tokenBudget) continue;  // a smaller one may fit
    used += tokens;
    out.push_back(sc.second);
  }
  return out;
}

std::string ContextManager::buildMemoryBlock(const std::string& sessionScope,
                                             const std::string& query,
                                             long long tokenBudget) {
  if (tokenBudget <= 0) return std::string();
  const long long now = nowMs();  // the age baseline ✓ (ONE clock read ✓).
  std::string kvBlock;      // the operator's explicit facts ✓
  std::string recordBlock;  // the distilled project facts ✓
  // THE SECTION HEADERS ARE PART OF THE INJECTION ✓ — they are shipped to
  // the model ✓, so they are RESERVED from the budget upfront ✓ (a header
  // that overflows the budget would be a hole no compaction can close ✓).
  const std::string kvHeader =
      "# Memory (the operator's explicit facts — always live).\n";
  const std::string kvFooter =
      "They persist restart/compaction. Use `remember` to update.\n";
  // THE HEADER TEACHES THE RULE ✓ (G1 Task 5 — recall-time staleness ✓,
  // claude-code's memoryTypes.ts:245-255 shape ✓): memories are
  // POINT-IN-TIME observations ✓ — the model verifies a file:line claim
  // against the CURRENT code before asserting it ✓. The header is part of
  // the injection ✓ (budget-reserved above ✓).
  const std::string recHeader =
      "# Distilled project facts (learned from the session's work — the "
      "durable conventions, commands and decisions). Memories are "
      "POINT-IN-TIME observations: verify a file:line claim against the "
      "CURRENT code before asserting it.\n";
  long long used = nexus::estimateTokens(kvHeader) +
                   nexus::estimateTokens(kvFooter) +
                   nexus::estimateTokens(recHeader);
  if (used > tokenBudget) return std::string();
  // THE OPERATOR'S EXPLICIT FACTS (the legacy KV) — the session scope
  // FIRST (the session's rows are the most relevant), then "main" (the
  // global facts). A key collision resolves to the session row.
  const auto sessMems = listMemories(sessionScope, 32);
  std::set<std::string> sessKeys;
  for (const auto& m : sessMems) sessKeys.insert(m.key);
  auto addRow = [&](const std::string& key, const std::string& value) {
    // THE AGENT'S INTERNAL ROWS ARE NOT FACTS ✓ (the usage counters ✓,
    // the subagent state ✓, the seed ledger ✓) — they are bookkeeping ✓ and
    // they must never ride the injection ✓ (the live test's wart ✓).
    if (isInternalMemoryKey(key)) return;
    const std::string line = "- " + key + ": " + value + "\n";
    const long long tokens = nexus::estimateTokens(line);
    if (used + tokens > tokenBudget) return;  // skipped, not fatal
    used += tokens;
    kvBlock += line;
  };
  for (const auto& m : sessMems) addRow(m.key, m.value);
  for (const auto& m : listMemories("main", 32))
    if (!sessKeys.count(m.key)) addRow(m.key, m.value);
  // THE DISTILLED RECORDS — by SIMILARITY to the query, under what is left
  // of the budget. The global scope ("main") holds the distilled facts
  // (the capture writes them there — they are the PROJECT's facts, so they
  // outlive the session); the session scope holds whatever a future
  // writer put there.
  const long long left = tokenBudget - used;
  if (left > 0) {
    auto records = selectRecords("main", query, left);
    const auto sessRecords = selectRecords(sessionScope, query, left);
    records.insert(records.end(), sessRecords.begin(), sessRecords.end());
    // THE RANKING ✓ (G4 — the combined score): sim * (0.6 + 0.4 *
    // confidence) — the similarity order SURVIVES ✓ (the primary factor),
    // confidence MODULATES ✓, recency tie-breaks ✓ (updatedAt DESC, then
    // id ASC). The old confidence-only re-sort threw the similarity order
    // away ✓ (the audit's G4 ✓). The sim is recomputed here ✓ (the records
    // carry their frozen sketches ✓; the set is budget-bounded ✓).
    const auto querySketch =
        query.empty() ? std::vector<nexus::SketchEntry>()
                      : nexus::sketchVector(query, kMemorySketchEntries);
    std::sort(records.begin(), records.end(),
              [&querySketch](const MemoryRecord& a, const MemoryRecord& b) {
                const double sa = querySketch.empty()
                                      ? 0.0
                                      : nexus::sketchSimilarity(querySketch,
                                                                a.sketch);
                const double sb = querySketch.empty()
                                      ? 0.0
                                      : nexus::sketchSimilarity(querySketch,
                                                                b.sketch);
                const double scoreA = sa * (0.6 + 0.4 * a.confidence);
                const double scoreB = sb * (0.6 + 0.4 * b.confidence);
                if (scoreA != scoreB) return scoreA > scoreB;
                if (a.updatedAt != b.updatedAt) return a.updatedAt > b.updatedAt;
                return a.id < b.id;
              });
    for (const auto& r : records) {
      // THE OPERATOR'S OWN RECORDS RIDE THE EXPLICIT SECTION ✓ (the KV ✓ —
      // always live ✓) — the similarity section is the LEARNED channel ✓
      // (the distilled facts ✓), so the operator's fact is never injected
      // TWICE ✓ (the `remember` tool writes both ✓).
      if (r.provenance == "operator") continue;
      // THE SHIPPED LINE ✓ (G4 — ONE estimator ✓): the SAME string the
      // selection charged ✓ (the age suffix rides Task 5's shape ✓ —
      // staleness is visible AT THE LINE ✓, the header teaches the rule ✓).
      const std::string line = memoryRecordLine(r, now);
      const long long tokens = nexus::estimateTokens(line);
      if (used + tokens > tokenBudget) continue;
      used += tokens;
      recordBlock += line;
    }
  }
  std::string block;
  if (!kvBlock.empty()) {
    block += kvHeader;
    block += kvBlock;
    block += kvFooter;
  }
  if (!recordBlock.empty()) {
    if (!block.empty()) block += "\n";
    block += recHeader;
    block += recordBlock;
  }
  return block;
}

std::vector<ContextManager::MemoryRecord> ContextManager::bandCandidates(
    const std::string& sessionScope,
    const std::vector<std::pair<int, std::uint64_t>>& buckets) {
  std::vector<MemoryRecord> out;
  if (!db_) return out;
  std::vector<std::string> ids;
  for (const auto& b : buckets) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT memory_id FROM memory_band WHERE band = ?"
                           " AND bucket = ?;",
                           -1, &st, nullptr) != SQLITE_OK)
      continue;
    sqlite3_bind_int(st, 1, b.first);
    sqlite3_bind_int64(st, 2, (long long)b.second);
    while (sqlite3_step(st) == SQLITE_ROW)
      ids.push_back((const char*)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
  }
  for (const auto& id : ids) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT id, fact, provenance, confidence, status,"
                           " created_at, updated_at, COALESCE(prev_digest,''),"
                           " payload, COALESCE(sketch,'') FROM memory_record"
                           " WHERE id = ? AND scope = ?;",
                           -1, &st, nullptr) != SQLITE_OK)
      continue;
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
      MemoryRecord r;
      r.id = (const char*)sqlite3_column_text(st, 0);
      r.fact = (const char*)sqlite3_column_text(st, 1);
      r.provenance = (const char*)sqlite3_column_text(st, 2);
      r.confidence = sqlite3_column_double(st, 3);
      r.status = (const char*)sqlite3_column_text(st, 4);
      r.createdAt = sqlite3_column_int64(st, 5);
      r.updatedAt = sqlite3_column_int64(st, 6);
      r.prevDigest = (const char*)sqlite3_column_text(st, 7);
      r.payload = (const char*)sqlite3_column_text(st, 8);
      r.sketch = nexus::decodeSketch(
          nexus::columnBlob(st, 9));
      out.push_back(std::move(r));
    }
    sqlite3_finalize(st);
  }
  return out;
}

bool ContextManager::recordExists(const std::string& sessionScope,
                                  const std::string& id) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || id.empty()) return false;
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(db_,
                         "SELECT 1 FROM memory_record WHERE id = ? AND"
                         " scope = ? LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  const bool found = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return found;
}

int ContextManager::migrateLegacyMemories() {
  // THE LEGACY KV ROWS (the snapshot ✓ — the lock is NOT held across the
  // conversion ✓ — `rememberRecord` takes it ✓).
  struct Row {
    std::string scope;
    std::string key;
    std::string value;
  };
  std::vector<Row> rows;
  {
    std::lock_guard<std::mutex> lock(dbMutex_);
    if (!db_) return 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT session_scope, key, value FROM agent_memory;",
                           -1, &st, nullptr) != SQLITE_OK)
      return 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
      Row r;
      r.scope = (const char*)sqlite3_column_text(st, 0);
      r.key = (const char*)sqlite3_column_text(st, 1);
      r.value = (const char*)sqlite3_column_text(st, 2);
      rows.push_back(std::move(r));
    }
    sqlite3_finalize(st);
  }
  int created = 0;
  for (const auto& r : rows) {
    // THE AGENT'S INTERNAL ROWS ARE NOT FACTS ✓ (the usage counters ✓,
    // the subagent state ✓, the seed ledger ✓) — they stay bookkeeping ✓.
    if (isInternalMemoryKey(r.key)) continue;
    if (r.key.empty() || r.value.empty()) continue;
    // THE FACT TEXT ✓ — the same shape the `remember` tool writes ✓ (so a
    // row migrated here and a row written by the tool are the SAME record
    // ✓ — the content-addressed id ✓).
    const std::string fact = r.key + ": " + r.value;
    if (recordExists(r.scope, memoryRecordId(fact))) continue;  // idempotent ✓
    rememberRecord(r.scope, fact, "operator", r.value, 1.0, "open");
    ++created;
  }
  return created;
}

bool ContextManager::isRecordHead(const std::string& sessionScope,
                                  const std::string& id) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  if (!db_ || id.empty()) return false;
  // A record is a HEAD when nothing supersedes it: no other record in the
  // scope names it as its prev_digest.
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(db_,
                         "SELECT 1 FROM memory_record WHERE scope = ? AND"
                         " prev_digest = ? LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(st, 1, sessionScope.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, id.c_str(), -1, SQLITE_TRANSIENT);
  const bool superseded = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return !superseded;
}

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
  // THE SQL-SIDE INTERNAL FILTER ✓ (G4 — the audit's finding ✓): the
  // bookkeeping rows (usage./subagent./seed./condense.) are excluded IN
  // THE QUERY ✓, so the LIMIT counts REAL facts only ✓ — the old shape let
  // a scope crowded with usage rows push the real facts past the cap
  // UNSEEN ✓ (the C++-side filter ran AFTER the LIMIT ✓ — it cannot
  // restore rows the query never fetched ✓).
  const char* sql =
      "SELECT key, value, updated_at FROM agent_memory"
      " WHERE session_scope = ?"
      " AND key NOT LIKE 'usage.%' AND key NOT LIKE 'subagent.%'"
      " AND key NOT LIKE 'seed.%' AND key NOT LIKE 'condense.%'"
      " ORDER BY updated_at DESC LIMIT ?;";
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

bool ContextManager::latestCheckpointSummary(const std::string& sessionId,
                                             std::string& out) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  out.clear();
  if (!db_ || sessionId.empty()) return false;
  // THE FOLD-BASED CHECKPOINT ✓ — the compaction writes its summary as a
  // `compaction/summary` EVENT ✓ (the legacy `compactions` table is a
  // Phase-1 artifact ✓ — its covers_id names legacy row ids ✗).
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(db_,
                         "SELECT data FROM session_events WHERE session_id = ?"
                         " AND type = 'compaction/summary'"
                         " ORDER BY seq DESC LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_text(st, 1, sessionId.c_str(), -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char* data = sqlite3_column_text(st, 0);
    const std::string payload = data ? reinterpret_cast<const char*>(data) : "";
    rapidjson::Document root;
    if (parseJson(payload, root) && root.IsObject() &&
        root.HasMember("summary") && root["summary"].IsString()) {
      out = std::string(root["summary"].GetString(),
                        root["summary"].GetStringLength());
      found = true;
    }
  }
  sqlite3_finalize(st);
  return found;
}

}  // namespace nexus

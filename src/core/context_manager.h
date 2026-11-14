#ifndef NEXUS_CONTEXT_MANAGER_H
#define NEXUS_CONTEXT_MANAGER_H

// nexus-agent's persistence layer: conversation history + deep paging +
// pre-destructive-action backups.
//
// A single fixed-name table (`conversation_history`) keyed by session id,
// since this is a local multi-session agent rather than a network service.
//
// TIMESTAMP UNIT CONTRACT:
// `timestamp` is unix epoch MILLISECONDS. Call sites rely on millis.

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "core/session_fold.h"  // the typed event shape (dependency-free)

namespace nexus {

struct Message {
  long long id = -1;        // sqlite rowid; -1 when not loaded from db
  std::string sessionId;    // only populated by queries that SELECT it
  std::string role;         // "user" | "assistant" | "tool" | ...
  std::string content;
  std::string tool_call_id; // tool-result linkage ("" for plain turns)
  long long timestamp = 0;  // epoch MILLISECONDS
};

class ContextManager {
public:
  // `protectedSessionId` (optional) is the session the caller must not
  // destroy; eraseSession() refuses to erase it. Lets the UI thread hand
  // ContextManager the active session for defense-in-depth.
  explicit ContextManager(const std::string& dbPath,
                          const std::string& protectedSessionId = "");
  ~ContextManager();

  ContextManager(const ContextManager&) = delete;
  ContextManager& operator=(const ContextManager&) = delete;

  const std::string& dbPath() const { return dbPath_; }

  // Did the database actually open? When false, EVERYTHING below silently
  // no-ops — the ctor prints to stderr but callers should surface it
  // themselves (Agent::Agent emits an Error event on !ok()). No silent
  // history loss.
  bool ok() const { return db_ != nullptr; }

  // Insert one turn. Sets msg.timestamp to now (ms) when it is 0.
  // Returns the new row's id, or 0 when the insert failed. The id lets the
  // caller map the in-memory conversation onto the durable rows — the
  // compaction checkpoint's covers_id must name a REAL row.
  long long addMessage(const std::string& sessionId, Message msg);

  // Most-recent N rows for this session, CHRONOLOGICAL (oldest-first).
  // Selection is `ORDER BY id DESC LIMIT ?` reversed in C++ — do NOT
  // "fix" this back to ORDER BY timestamp ASC LIMIT N: that returns the
  // OLDEST N forever and starves the model of recent context.
  std::vector<Message> getHistory(const std::string& sessionId, int limit);

  // Page older than `beforeId` (exclusive), chronological, up to limit.
  // Pass the smallest id already held (oldest row of the previous page).
  std::vector<Message> getOlderHistory(const std::string& sessionId,
                                       long long beforeId, int limit);

  // Consistent snapshot via sqlite online-backup API (safe while other
  // threads write). Returns false on any failure — callers must treat a
  // failed backup as veto against destructive follow-ups.
  bool backupDatabase(const std::string& outPath);

  // === Subagent fork support (dsh subagent-fork-in-process port) ==========
  // The boundary row id of `sessionId`'s CURRENT turn: the newest user row
  // that is a real prompt (not a "Tool results:" row). Everything STRICTLY
  // BELOW it is the balanced prefix of completed turns — the valid seed
  // for a forked child (dsh: "the current tool-call turn is unbalanced and
  // cannot be replayed"). Returns -1 when the session has no rows.
  long long lastUserPromptRowId(const std::string& sessionId);

  // Copy `from`'s history rows with id < `beforeExclusive` into `to`
  // (INSERT ... SELECT — one statement, one implicit transaction). Child
  // rows keep role/content/timestamp; tool_call_id is NOT copied (it is
  // request-scoped). Returns the copied row count, or -1 on failure.
  long long copyHistoryToSession(const std::string& from,
                                 const std::string& to,
                                 long long beforeExclusive);

  // === agent memory ==========================================================
  // Cross-session persistent memory for the coding agent: durable "remember"
  // notes the model saves explicitly and re-reads on session start. Keys are
  // short slugs, values are plain text.
  // Real read on startSession and an index of keys when listing.
  struct MemoryEntry {
    std::string key;
    std::string value;
    long long updatedAt = 0;
  };

  // Insert or overwrite one memory entry. Sets updatedAt to now (ms) when
  // the caller leaves it 0.
  void setMemory(const std::string& sessionScope, const std::string& key,
                 const std::string& value);

  // Most-recent-N memories for the session scope, newest-first.
  std::vector<MemoryEntry> listMemories(const std::string& sessionScope,
                                        int limit = 32);

  // Fetch one memory entry. Returns false if not found (leaves `out` as-is).
  bool getMemory(const std::string& sessionScope, const std::string& key,
                 MemoryEntry* out);

  // Remove one memory. Returns whether a row actually existed.
  bool deleteMemory(const std::string& sessionScope, const std::string& key);

  /// One registry row: the session's id, its human-readable TITLE ("" =
  /// untitled ✓) and its last-used time (epoch ms ✓).
  ///
  /// The id NEVER changes ✓ (a rename writes the title only ✓ — opencode
  /// parity ✓).
  struct SessionInfo {
    std::string id;
    std::string title;
    long long lastUsed = 0;
  };

  /// Ordered list of the sessions in the DB (used by /sessions and
  /// --resume). Newest-first by last-used time ✓.
  ///
  /// The sources are the `sessions` table and the TYPED LOG ✓ — the
  /// legacy conversation_history table is NOT joined ✓ (it is no longer
  /// written ✓ and nothing depends on it ✓).
  std::vector<SessionInfo> listSessions();

  /// RENAME a session: writes its title column ✓ (the id never changes
  /// ✓). An empty title clears it ✓ (the untitled label ✓). Returns
  /// false when the session does not exist ✓ (nothing is created ✓).
  bool renameSession(const std::string& sessionId, const std::string& title);

  /// The session's title ("" when untitled or unknown ✓).
  std::string sessionTitle(const std::string& sessionId);

  // === transcript events (plan C resume replay) ============================
  // One row per painted transcript row, in paint order. Kinds and payload
  // fields: "line" (who, text), "tool_start" (name, arg marquee preview),
  // "tool_end" (name, preview, bytes, more_lines, is_error),
  // "thought_settled" (title, body capped by the writer).
  // `payload` is a JSON OBJECT string; parse failures on read are SKIPPED
  // (a corrupt row must never break a resume).
  struct TranscriptEvent {
    long long seq = 0;
    std::string kind;
    std::string payload;  // raw JSON object string, kind-specific fields
    long long ts = 0;
  };

  /// Append one event; seq is MAX(seq)+1 for the session (mutex-guarded).
  /// `ts` set to now (ms). No-op when the DB failed to open.
  void recordTranscriptEvent(const std::string& sessionId,
                             const std::string& kind,
                             const std::string& jsonPayload);

  /// All events for the session ordered by seq (empty = pre-table session).
  std::vector<TranscriptEvent> getTranscriptEvents(
      const std::string& sessionId);

  // === compactions (the memory-system fixes plan, 2026-10-25) =============
  // The durable per-session context checkpoint: ONE row per COMPLETED
  // compaction (append-only — a consolidating re-compaction appends the
  // new checkpoint, never updates the old row), read back as "latest".
  // `covers_id` is the MAX conversation_history row id the summary
  // replaces; request-build ships [checkpoint message] + rows with
  // id > covers_id — covered rows are NEVER deleted (request-shape
  // projection, the opencode boundary-read model).
  struct CompactionRow {
    long long coversId = 0;
    std::string summary;
    long long tokensBefore = 0;  /// estimated tokens of the shadowed span
    long long tokensAfter = 0;   /// estimated tokens of the checkpoint
    long long createdAt = 0;     /// epoch ms
  };

  /// Append one completed checkpoint; `createdAt` = now (ms). No-op when
  /// the DB failed to open. Returns false on prepare/step failure.
  bool recordCompaction(const std::string& sessionId,
                        const std::string& summary, long long coversId,
                        long long tokensBefore, long long tokensAfter);

  /// The newest checkpoint for the session (by rowid — insertion order).
  /// False when the session has none.
  bool latestCompaction(const std::string& sessionId, CompactionRow& out);

  /**
   * The typed session log (Phase 2, 2026-11-12).
   *
   * The session's durable record becomes a TYPED EVENT LOG: one row per
   * event, append-only, with the seqs contiguous per session (dsh's
   * SessionSeq). The model's context is a FOLD over this log (the
   * surface) — the legacy conversation_history table is the backfill's
   * source, not the model's view.
   *
   * The event shape lives in core/session_fold.h (dependency-free ✓ — the
   * fold is pure logic and must not pull SQLite).
   */

  /// Append one event; returns its seq (0 on failure). The seq is the
  /// next contiguous number for the session (allocated under the DB lock
  /// ✓ — two writers on one session cannot get the same seq ✓).
  long long appendEvent(const std::string& sessionId, const std::string& type,
                         const std::string& dataJson);
  /// The session's events in seq order. `fromSeq` skips the earlier ones
  /// (the fold streams the log ✓); `limit` 0 = all of them.
  std::vector<SessionEvent> getEvents(const std::string& sessionId,
                                      long long fromSeq = 0, int limit = 0);

  /// Delete a session's events (the eraseSession cascade ✓).
  void eraseSessionEvents(const std::string& sessionId);

  /// Does the session have an event of this type? (The system message is
  /// logged ONCE per session ✓ — a system change is a replacement, which
  /// lands with Phase 3's compaction on the fold.)
  bool hasEventType(const std::string& sessionId, const std::string& type);


  // Delete the memory row AND all conversation rows for a session. The CLI
  // name for this is /session delete — kept together so the two tables
  // can't disagree.
  bool eraseSession(const std::string& sessionId);

  // Stamp (or create) a session row. Called by Agent on every session
  // switch so /session list can show recency-ordered names.
  void touchSession(const std::string& sessionId);

 private:
  /// The session's next seq (the allocation is once per session, not once
  /// per event ✓ — the probe measured the MAX(seq) query at 633 us/event).
  bool readNextSeq(const std::string& sessionId, long long& seq);
  bool insertEvent(const std::string& sessionId, long long seq,
                   const std::string& type, const std::string& dataJson,
                   long long ts);

  std::string dbPath_;
  std::string protectedSessionId_;
  sqlite3* db_ = nullptr;
  std::mutex dbMutex_;
  std::map<std::string, long long> nextSeq_;
};

}  // namespace nexus

#endif  // NEXUS_CONTEXT_MANAGER_H

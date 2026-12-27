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

#include "core/session_fold.h"
#include "core/memory_sketch.h"  // the typed event shape (dependency-free)

namespace nexus {

/// THE INJECTION'S TOKEN BUDGET ✓ (2026-11-18 ✓ — the operator's ruling ✓):
/// the memory block's byte cap (65536 ✓) expressed in TOKENS ✓ at the
/// chars/4 estimate ✓ (16384 ✓) — the spec's estimator ✓ (estimateTokens ✓).
///
/// WHY IT MOVED (the live evidence ✓): the budget was 2048 tokens ✓ and the
/// operator's OWN explicit facts (the KV rows ✓ — 17 rows ≈ 4300 tokens ✓)
/// filled it ✓ — the learned channel ✓ (the similarity-selected distilled
/// records ✓ — the whole point of the redesign ✓) was STARVED ✓ and never
/// rode a request ✓ (the live dump ✓: the "# Distilled project facts"
/// section was absent ✓). The block stays BOUNDED ✓ (the spec §4 ✓: the
/// system prompt is outside the compacted span ✓, so an unbounded memory
/// block is a hole no compaction can close ✓) — 16K tokens ≈ 64KB ✓ is
/// ~6% of the operator's 262K window ✓.
inline constexpr long long kMemoryInjectionTokenBudget = 16384;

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

  // ===== THE MEMORY RECORD STORE (the 2026-11-16 phase 4, task 2 ✓) =====
  //
  // REA's shape ✓ (the spec §4 ✓): a CONTENT-ADDRESSED record ✓, the
  // revision chain ✓, and a FROZEN payload ✓ (a stored record is never
  // mutated in place ✓ — a change appends a REVISION ✓). The LSH sketch ✓
  // is the INDEX ✓ (§4a ✓) and the band rows live in `memory_band` ✓.

  /// One memory record ✓.
  struct MemoryRecord {
    std::string id;          ///< "ev_" + the sha256 of the content ✓
    std::string fact;        ///< the fact text ✓ (the retrieval key ✓)
    std::string provenance;  ///< operator / model / distill ✓
    double confidence = 0.0; ///< ✓
    std::string status;      ///< open / investigating / blocked / resolved ✓
    long long createdAt = 0;
    long long updatedAt = 0;
    std::string prevDigest;  ///< the revision chain ✓ ("" = a chain head ✓)
    std::string payload;     ///< the FROZEN payload ✓
    std::vector<nexus::SketchEntry> sketch;  ///< the INDEX ✓ (the spec §4a ✓
                                              ///< — the sketch column lives
                                              ///< on the record ✓)
  };

  /// Set a record ✓ — MERGE a near-duplicate ✓ (the band probe ✓ → the
  /// revision chain ✓) or append a NEW record ✓. Returns the record id ✓
  /// (the existing one ✓ when the content is unchanged ✓ — the frozen
  /// rule ✓).
  std::string rememberRecord(const std::string& sessionScope,
                             const std::string& fact,
                             const std::string& provenance,
                             const std::string& payload, double confidence,
                             const std::string& status);

  /// Every record in the scope ✓ (the history ✓ — the revisions ✓).
  std::vector<MemoryRecord> listRecords(const std::string& sessionScope);

  /// The chain HEADS ✓ (the records nothing supersedes ✓) — the live set ✓.
  std::vector<MemoryRecord> listRecordHeads(const std::string& sessionScope);

  /// Delete one record AND every band row pointing at it (ONE transaction —
  /// the lifecycle's delete primitive ✓, G1/G8 ✓; consumed by the condense
  /// apply, `remember clear`, and the operator surface). An ABSENT id or a
  /// DB failure -> false with ZERO rows touched (the rollback ✓ — the
  /// orphan-band incident's shape must not recur ✓: a record deleted
  /// WITHOUT its bands leaves ghost candidates poisoning the banded
  /// lookup ✓; the `memory_id` index makes the band sweep O(rows) ✓).
  /// Thread safety: the store API's contract ✓ (dbMutex_ guarded ✓).
  bool deleteRecord(const std::string& id);

  /// The records created since `sinceMs` ✓ (epoch ms ✓ — the condense
  /// gate's accumulation condition ✓, G1 Task 2). Store-GLOBAL ✓ (no scope
  /// filter — the gate counts the whole store ✓; the manifest itself is
  /// Task 3b's ✓).
  long long countRecordsCreatedSince(long long sinceMs);

  /// The injection selection ✓ — by SIMILARITY ✓ (not recency ✓) under a
  /// TOKEN budget ✓ (the bytes/4 estimate ✓ — the same one the planner
  /// uses ✓). The records come from the BANDED lookup ✓ (never a scan ✓).
  std::vector<MemoryRecord> selectRecords(const std::string& sessionScope,
                                          const std::string& query,
                                          long long tokenBudget);

  /// The newest checkpoint's summary text ✓ — the fold-based compaction's
  /// `compaction/summary` event ✓ (the legacy `compactions` table is a
  /// Phase-1 artifact ✓ — its covers_id names legacy row ids ✗). Returns
  /// false when the session has no checkpoint ✓.
  bool latestCheckpointSummary(const std::string& sessionId, std::string& out);

  /// The MIGRATION ✓ (the spec §4 ✓ — the phase-4 task 2 step 5 ✓ — the
  /// operator's instruction ✓): the legacy KV's FACT rows ✓ (the operator's
  /// explicit facts ✓) become records ✓ (the store ✓ — with their sketches
  /// ✓ — so they merge ✓ instead of accumulating near-duplicates ✓).
  ///
  /// The agent's INTERNAL rows ✓ (the usage counters ✓, the subagent state
  /// ✓, the seed's ledger ✓) stay bookkeeping ✓ — they are not facts ✓ and
  /// they never ride the injection ✓.
  ///
  /// ADDITIVE ✓ (the spec §4 ✓ — "new columns + the ids + the sketches" ✓):
  /// the KV rows are NOT deleted ✓ — the operator's facts keep the
  /// always-live channel ✓ — and the migration is IDEMPOTENT ✓ (the
  /// content-addressed id ✓).
  ///
  /// Returns the number of RECORDS CREATED ✓ (0 when there is nothing to
  /// migrate ✓ — the steady state ✓).
  int migrateLegacyMemories();

  /// The memory block for the injection ✓ — the operator's EXPLICIT facts ✓
  /// (the legacy KV ✓ — the session scope first ✓, then "main" ✓) plus the
  /// DISTILLED RECORDS ✓ (selected by SIMILARITY ✓ to `query` ✓) — all
  /// under ONE token budget ✓.
  ///
  /// The budget is in TOKENS ✓, not bytes ✓ (the 8192-byte cap became a
  /// token budget ✓): the injected block lives in the SYSTEM PROMPT ✓ —
  /// outside the compacted span ✓ — so an unbounded memory block is a hole
  /// no compaction can close ✓.
  ///
  /// An oversized row is SKIPPED ✓, never fatal ✓ (one giant value must not
  /// eat the prompt ✓ — nor erase the other rows ✓).
  std::string buildMemoryBlock(const std::string& sessionScope,
                                const std::string& query,
                                long long tokenBudget);

 private:
  /// The banded lookup's candidates ✓ (the spec §4a ✓ — never a scan ✓):
  /// the band rows point at the records ✓.
  std::vector<MemoryRecord> bandCandidates(
      const std::string& sessionScope,
      const std::vector<std::pair<int, std::uint64_t>>& buckets);

  /// Is the record a chain HEAD ✓ (nothing supersedes it ✓)?
  bool isRecordHead(const std::string& sessionScope, const std::string& id);

  /// Does the scope hold a record with this id ✓ (the content-addressed
  /// id ✓ — the migration's idempotence check ✓)?
  bool recordExists(const std::string& sessionScope, const std::string& id);

 public:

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

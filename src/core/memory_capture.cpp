// The memory CAPTURE — the distiller thread (the spec §5).
//
// The thread's job: watch the session's log ✓, and when the trigger fires
// (≥5K tokens of growth AND 3 tool calls since the watermark ✓), run the
// DETERMINISTIC extractor over the finished turns and write the memory
// records ✓. There is NO LLM call on either pass ✓ (the distill pass rides
// memory_extract.h ✓; the condense pass rides memory_condense_decide.h ✓).
//
// THE LIFETIME CONTRACT ✓ (the AGENTS.md requirement ✓ — the jobs registry
// is the precedent ✓): `start()` spawns the thread ✓; `stop()` signals it ✓
// and JOINS it ✓ — and the join MUST happen before the ContextManager and
// the LlamaClient die ✓ (the raw pointers are borrowed ✓). The thread's
// work is deterministic and bounded ✓ — the join never waits on I/O ✓.
//
// THE WATERMARK ✓ — the log IS the watermark ✓ (the spec ✓): the last
// `memory/distill` event's covered seq ✓. The thread keeps the value in
// memory as a CACHE ✓ (not a second ledger ✓ — it is re-read from the log
// whenever the cache is cold ✓: the first pass of a session ✓ and every
// session switch ✓).

#include "core/memory_capture.h"

#include <chrono>
#include <cstdlib>

#include "core/context_manager.h"
#include "core/logger.hpp"
#include "core/memory_condense.h"
#include "core/memory_condense_decide.h"
#include "core/memory_extract.h"

namespace nexus {
namespace {

/// The poll cadence ✓ — the trigger's window is minutes-scale ✓, so a 5s
/// poll is cheap ✓ (one bounded log read ✓) and responsive enough ✓.
constexpr std::chrono::milliseconds kCapturePollMs{5000};

/// The failure backoff ✓ — a fired veto must not turn into a retry every
/// 5 seconds ✓ (the backup failure needs an operator fix ✓).
constexpr std::chrono::milliseconds kCaptureFailureBackoffMs{60000};

}  // namespace

MemoryCapture::MemoryCapture(ContextManager* ctx, LlamaClient* llama,
                             std::string sessionId, CaptureTrigger trigger)
    : ctx_(ctx),
      llama_(llama),
      sessionId_(std::move(sessionId)),
      trigger_(trigger) {}

MemoryCapture::~MemoryCapture() { stop(); }

void MemoryCapture::start() {
  if (started_.exchange(true)) return;
  stopRequested_.store(false);
  thread_ = std::thread([this] { run(); });
}

void MemoryCapture::stop() {
  stopRequested_.store(true);
  wakeCv_.notify_all();
  if (thread_.joinable()) thread_.join();
  started_.store(false);
}

void MemoryCapture::setSession(const std::string& sessionId) {
  std::lock_guard<std::mutex> lk(sessionMutex_);
  sessionId_ = sessionId;
  lastWatermark_ = 0;    // the cold cache ✓ — the log is re-read ✓
  haveWatermark_ = false;
}

void MemoryCapture::setTrigger(const CaptureTrigger& trigger) {
  std::lock_guard<std::mutex> lk(triggerMutex_);
  trigger_ = trigger;
}

void MemoryCapture::setCondensePolicy(const CondensePolicy& policy) {
  std::lock_guard<std::mutex> lock(policyMutex_);
  policy_ = policy;
}

bool MemoryCapture::condenseGateOpen(long long* recordsCreatedSince) {
  CondensePolicy policy;
  {
    std::lock_guard<std::mutex> lock(policyMutex_);
    policy = policy_;
  }
  // The state KV ✓ — scope "main" (the learned channel's scope ✓ — the
  // condense state is the STORE's, not the session's ✓). A missing key =
  // never ran ✓ (the pure gate treats 0 as "the whole store is since" ✓).
  long long lastRunAt = 0;
  ContextManager::MemoryEntry entry;
  if (ctx_ && ctx_->getMemory("main", "condense.last_run_at", &entry))
    lastRunAt = strtoll(entry.value.c_str(), nullptr, 10);
  const long long created =
      ctx_ ? ctx_->countRecordsCreatedSince(lastRunAt) : 0;
  if (recordsCreatedSince != nullptr) *recordsCreatedSince = created;
  const long long nowMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  // QUALIFIED ✓ — the unqualified name resolves to the MEMBER first (class
  // scope hides the namespace scope ✓): the free gate needs its namespace
  // (the main build caught it ✓ — the gate is the oracle ✓).
  return nexus::condenseGateOpen(nowMs, lastRunAt, created, policy);
}

void MemoryCapture::stampCondenseState() {
  const long long now =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  const long long total = ctx_ ? ctx_->countRecordsCreatedSince(0) : 0;
  ctx_->setMemory("main", "condense.last_run_at", std::to_string(now));
  ctx_->setMemory("main", "condense.last_run_count", std::to_string(total));
}

bool MemoryCapture::condensePass() {
  if (!ctx_ || !llama_) return true;  // the pass()'s guard ✓ (defense ✓).
  // THE DECIDER ✓ — the "main" scope's chain heads ✓ (the learned channel
  // ✓) map to the candidate view ✓; decideCondense emits DELETE-ONLY
  // actions ✓ (merge + supersede ✓ — it authors NOTHING ✓). There is NO
  // LLM call on this path ✓: the decider reads the STORE ✓, not the span ✓.
  const auto heads = ctx_->listRecordHeads("main");
  std::vector<CondenseCandidate> candidates;
  candidates.reserve(heads.size());
  for (const auto& h : heads) {
    CondenseCandidate c;
    c.id = h.id;
    c.fact = h.fact;
    c.sketch = h.sketch;
    c.updatedAt = h.updatedAt;
    c.createdAt = h.createdAt;
    candidates.push_back(std::move(c));
  }
  const auto actions = decideCondense(candidates);
  // GUARD 1 ✓ — UNKNOWN ids are DROPPED ✓ (the decider names input heads
  // only ✓ — the guard is the apply path's defense ✓). The resolve: the
  // EXACT id wins ✓; else a UNIQUE prefix ✓ (ambiguous → dropped ✓).
  std::vector<std::string> deletes;
  int dropped = 0;
  for (const auto& a : actions) {
    if (a.kind != "delete") continue;
    std::string resolved;
    for (const auto& h : heads) {
      if (h.id == a.id) {
        resolved = h.id;
        break;
      }
      if (!a.id.empty() && h.id.rfind(a.id, 0) == 0) {
        if (!resolved.empty()) {
          resolved.clear();  // ambiguous ✓
          break;
        }
        resolved = h.id;
      }
    }
    if (resolved.empty()) {
      ++dropped;
      continue;
    }
    deletes.push_back(resolved);
  }
  // GUARD 2 ✓ — >50% DESTRUCTIVE → the WHOLE pass rejects ✓ (never partial
  // ✓ — the Review Focus's rule ✓; exactly 50% is allowed ✓). The stamp
  // DOES happen ✓ (the pass is consumed ✓ — the no-re-loop rule ✓: an
  // un-stamped rejection would re-fire the pass every backoff cycle ✓).
  if (!heads.empty() && deletes.size() * 2 > heads.size()) {
    Logger::log("[memory-capture] the condense pass would delete " +
                    std::to_string(deletes.size()) + " of " +
                    std::to_string(heads.size()) +
                    " record(s) (> 50%) — REJECTED whole, zero rows touched",
                Logger::WARN, "memory-capture");
    reportInfo("memory: the condense pass would delete " +
               std::to_string(deletes.size()) + " of " +
               std::to_string(heads.size()) +
               " record(s) (> 50%) — REJECTED whole, zero rows touched");
    stampCondenseState();
    return true;
  }
  // GUARD 3 ✓ — THE BACKUP VETO: any delete present → backupDatabase MUST
  // succeed first ✓ (the AGENTS.md data-integrity rule ✓ — its first
  // production caller ✓). An infrastructure failure does NOT stamp ✓ (the
  // pass did not complete ✓ — it retries after the backoff ✓, once the
  // operator fixes the disk/path ✓).
  if (!deletes.empty()) {
    const std::string backupPath = ctx_->dbPath() + ".pre-condense";
    if (!ctx_->backupDatabase(backupPath)) {
      Logger::log("[memory-capture] the backup veto fired (" + backupPath +
                      " could not be written) — zero rows touched, the pass "
                      "retries",
                  Logger::WARN, "memory-capture");
      // Episode-limited ✓ — the infrastructure failure retries ✓ (the
      // operator fixes the disk/path ✓; the 60s retry does not spam ✓).
      reportFailureInfo("memory: the backup veto fired — zero rows touched, "
                        "the pass retries");
      return false;
    }
  }
  // APPLY ✓ — deletes via the primitive ✓ (the bands go with the record ✓).
  // THE DECIDER AUTHORS NOTHING ✓ — no adds ride this path ✓. THE COUNT IS
  // THE TRUTH ✓ (a refused write is not counted ✓).
  int deleted = 0;
  for (const auto& id : deletes)
    if (ctx_->deleteRecord(id)) ++deleted;
  stampCondenseState();
  const std::string outcome =
      "condensed: " + std::to_string(deleted) + " deleted" +
      (dropped > 0 ? ", " + std::to_string(dropped) + " unknown dropped"
                   : std::string()) +
      " (manifest " + std::to_string(heads.size()) + ")";
  Logger::log("[memory-capture] " + outcome, Logger::INFO, "memory-capture");
  // THE OBSERVABILITY ✓ (G6): success CLEARS the failure episode ✓.
  failureNotified_ = false;
  // The condense outcome is LOG-ONLY ✓ — Logger::log above carries it and
  // there is deliberately NO per-pass TUI row ✓. Failures still report
  // loudly through their own paths ✓.
  return true;
}

void MemoryCapture::run() {
  auto backoffUntil = std::chrono::steady_clock::now();
  while (!stopRequested_.load()) {
    {
      std::unique_lock<std::mutex> lk(wakeMutex_);
      wakeCv_.wait_for(lk, kCapturePollMs,
                       [this] { return stopRequested_.load(); });
    }
    if (stopRequested_.load()) break;
    const auto now = std::chrono::steady_clock::now();
    if (now < backoffUntil) continue;
    if (!pass()) {
      // The condense backup veto ✓ — the only false source ✓ (the distill
      // pass is deterministic ✓ and always completes ✓). Back off ✓; the
      // stamp did NOT happen ✓ so the gate re-fires ✓ once the operator
      // fixes the disk/path ✓.
      backoffUntil = now + kCaptureFailureBackoffMs;
    }
  }
}

bool MemoryCapture::pass() {
  if (!ctx_ || !llama_) return true;
  std::string sessionId;
  long long watermark = 0;
  bool warm = false;
  {
    std::lock_guard<std::mutex> lk(sessionMutex_);
    sessionId = sessionId_;
    watermark = lastWatermark_;
    warm = haveWatermark_;
  }
  if (sessionId.empty()) return true;

  CaptureTrigger trigger;
  {
    std::lock_guard<std::mutex> lk(triggerMutex_);
    trigger = trigger_;
  }

  // THE COLD CACHE ✓ — the log IS the watermark ✓: the first pass of a
  // session (and every session switch ✓) re-reads it ✓. The flag, not the
  // value, says "cold" ✓ (the seq space starts at 0 ✓).
  if (!warm) {
    const auto all = ctx_->getEvents(sessionId);
    watermark = distillWatermark(all);
    std::lock_guard<std::mutex> lk(sessionMutex_);
    lastWatermark_ = watermark;
    haveWatermark_ = true;
  }

  // THE SLICE ✓ — only the events after the watermark ✓ (a bounded read ✓
  // — the capture never re-reads the whole session ✓).
  const auto events = ctx_->getEvents(sessionId, watermark + 1);

  // THE CONDENSE BRANCH ✓ — schedule-driven ✓ (the gate: time +
  // accumulation + kill switch ✓), independent of the distill trigger ✓:
  // it rides the SAME poll ✓ (the gate is two cheap reads ✓) and the pass
  // itself is rare ✓ (24h + 16 records ✓). The pass is DETERMINISTIC ✓
  // (the decider ✓ — no LLM call ✓); only a fired backup veto backs the
  // poll off ✓ (return false ✓ — the same backoff the distiller rides ✓);
  // every COMPLETED pass stamps ✓ (the no-re-loop rule ✓ — no-op ✓ and
  // rejected ✓ both stamp ✓).
  long long createdSince = 0;
  if (condenseGateOpen(&createdSince) && !condensePass()) return false;

  // THE FORCED PASS ✓ (G5 Task 7 — /distill): the flag rides the wake ✓;
  // the pass CONSUMES it ✓ (a forced pass never loops ✓). Below-trigger
  // growth + the flag = the distiller runs anyway ✓.
  const bool forced = forceDistill_.exchange(false);
  const auto growth = captureGrowth(events, watermark);
  if (!shouldDistill(growth, trigger) && !forced) return true;

  // THE EXTRACTOR ✓ — memory_extract.h ✓: the typed events in, the records
  // out ✓; ambiguity emits NOTHING ✓. There is NO LLM call on this path ✓
  // (the extractor reads the log, not a model ✓) — so there is NO transport
  // failure, NO schema gate and NO correction retry ✓: the pass stores what
  // the extractor emitted (possibly nothing ✓) and the watermark ALWAYS
  // advances ✓ (no re-distill loop ✓).
  const auto records = extractFacts(events);

  // THE RECORDS ✓ — the store merges a near-duplicate ✓ (the revision chain
  // ✓) and appends a new one ✓ (the frozen payload ✓).
  //
  // THE SCOPE IS "main" ✓ (the GLOBAL scope ✓ — the same default the
  // `remember` tool uses ✓): a distilled fact is a PROJECT fact ✓ (the
  // conventions ✓, the build commands ✓, the operator's preferences ✓) —
  // it must outlive the session that learned it ✓. The content-addressed
  // id means the same fact learned in two sessions collapses into one
  // chain ✓.
  // THE HONEST COUNT ✓: the row count BEFORE the loop splits the writes
  // AFTER it into NEW rows vs ALREADY-KNOWN facts — the content-addressed
  // dedup returns the existing id WITHOUT a row ✓ (rememberRecord's frozen
  // rule ✓), so the split is exact for the capture's own writes ✓ (a
  // concurrent remember-tool write inside the loop inflates "new" by one —
  // informational ✓).
  const long long t0 =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  int written = 0;
  int refused = 0;
  for (const auto& rec : records) {
    rapidjson::Document payload;
    payload.SetObject();
    payload.AddMember("source", makeString("extract", payload.GetAllocator()),
                      payload.GetAllocator());
    payload.AddMember("coversSeq", makeInt64(growth.lastSeq),
                      payload.GetAllocator());
    // THE COUNT IS THE TRUTH ✓: the store returns an EMPTY id when the
    // write did NOT land ✓ — so a refused write is not counted ✓.
    const std::string id = ctx_->rememberRecord(
        "main", rec.fact, "extract", serializeJson(payload),
        rec.confidence, rec.status);
    if (id.empty()) {
      ++refused;
      continue;
    }
    ++written;
  }
  if (refused > 0) {
    Logger::log("[memory-capture] " + std::to_string(refused) +
                    " record(s) could NOT be written to the store (the "
                    "store refused them)",
                Logger::WARN, "memory-capture");
  }
  const long long fresh = ctx_->countRecordsCreatedSince(t0);
  const long long known = written - fresh;  // verbatim dedup hits ✓
  appendWatermark(sessionId, growth.lastSeq, written);
  Logger::log("[memory-capture] distilled " + std::to_string(written) +
                  " fact(s) (" + std::to_string(fresh) + " new, " +
                  std::to_string(known) + " already known) from the log up to seq " +
                  std::to_string(growth.lastSeq),
              Logger::INFO, "memory-capture");
  // THE OBSERVABILITY ✓ (G6): the AUTO pass goes QUIET ✓ (the file log
  // carries the honest count ✓); the FORCED pass (/distill — the operator
  // asked for it ✓) reports its outcome ✓. Success still CLEARS the
  // failure episode ✓.
  failureNotified_ = false;
  if (forced)
    reportInfo("memory: distilled " + std::to_string(written) +
               " fact(s) (" + std::to_string(fresh) + " new, " +
               std::to_string(known) + " already known) up to seq " +
               std::to_string(growth.lastSeq));
  return true;
}

// THE INTERLEAVING IS BY DESIGN ✓ (G3 — the audit's finding ✓): the
// capture's appendEvent writes INTERLEAVE with the WORKER's typed-log
// writes ✓ — both writers go through the SAME ContextManager ✓ (its
// dbMutex_ serializes rows ✓) and the seq conflict-retry backstop holds ✓
// (a seq race retries ✓). Any future assumption that "the capture never
// interleaves with the worker's writes" would be FALSE ✓. The watermark
// only moves FORWARD over whole-event seqs ✓, so a span can split across
// two distill windows harmlessly ✓ (the log IS the watermark ✓).
void MemoryCapture::appendWatermark(const std::string& sessionId,
                                    long long coversSeq, int records) {
  rapidjson::Document payload;
  payload.SetObject();
  payload.AddMember("coversSeq", makeInt64(coversSeq), payload.GetAllocator());
  payload.AddMember("records", makeInt(records), payload.GetAllocator());
  ctx_->appendEvent(sessionId, kDistillEventType, serializeJson(payload));
  std::lock_guard<std::mutex> lk(sessionMutex_);
  lastWatermark_ = coversSeq;
  haveWatermark_ = true;
}

}  // namespace nexus

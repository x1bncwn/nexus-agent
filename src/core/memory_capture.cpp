// The memory CAPTURE — the distiller thread (the 2026-11-16 memory system
// redesign, phase 4, task 3; the spec §5).
//
// The thread's job: watch the session's log ✓, and when the trigger fires
// (claude-code's shape: ≥5K tokens of growth AND 3 tool calls ✓), run the
// distiller fork over the finished turns since the watermark ✓ and write
// the memory records ✓.
//
// THE LIFETIME CONTRACT ✓ (the AGENTS.md requirement ✓ — the jobs registry
// is the precedent ✓): `start()` spawns the thread ✓; `stop()` signals it ✓
// and JOINS it ✓ — and the join MUST happen before the ContextManager and
// the LlamaClient die ✓ (the raw pointers are borrowed ✓). The Agent calls
// it right after `cancelCurrent()` ✓ — the cancel aborts the distiller's
// in-flight request ✓ so the join does not wait out the HTTP timeout ✓.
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
#include "core/llama_client.h"
#include "core/logger.hpp"
#include "core/memory_condense.h"

namespace nexus {
namespace {

/// The poll cadence ✓ — the trigger's window is minutes-scale ✓, so a 5s
/// poll is cheap ✓ (one bounded log read ✓) and responsive enough ✓.
constexpr std::chrono::milliseconds kCapturePollMs{5000};

/// The failure backoff ✓ — a transport failure must not turn into a retry
/// every 5 seconds ✓ (the provider would see a request storm ✓).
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

bool MemoryCapture::condensePass(const std::vector<SessionEvent>& events) {
  if (!ctx_ || !llama_) return true;  // the pass()'s guard ✓ (defense ✓).
  // THE MANIFEST ✓ — the "main" scope's heads ✓ (the learned channel ✓),
  // with the age in days ✓ (staleness visible at the decision point ✓ —
  // the recall-time age's twin ✓).
  const auto heads = ctx_->listRecordHeads("main");
  const long long nowMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  std::vector<CondenseManifestRow> manifest;
  manifest.reserve(heads.size());
  for (const auto& h : heads) {
    CondenseManifestRow row;
    row.id = h.id;
    row.fact = h.fact;
    row.ageDays = h.updatedAt > 0
                      ? (int)((nowMs - h.updatedAt) /
                              (1000LL * 60LL * 60LL * 24LL))
                      : 0;
    row.status = h.status;
    manifest.push_back(std::move(row));
  }
  // THE DIGEST ✓ — the recent activity ✓: the SAME slice the distiller
  // reads ✓, rendered through the capture's event rendering ✓ (the
  // buildDistillPrompt's work-log lines ✓), bounded ✓.
  std::string digest;
  for (const auto& ev : events) {
    const std::string line = captureEventText(ev);
    if (line.empty()) continue;
    digest += line + "\n";
    if (digest.size() > kCondenseDigestCharCap) break;
  }
  // THE CALL ✓ — the DISTILL ROLE ✓ (the same dedicated pool the distiller
  // rides ✓) + the contract as the SYSTEM prompt ✓ (the 2026-11-18 live
  // lesson ✓: the raw fork's default system prompt is the compaction's
  // neutral prose one and the system prompt OUTRANKS the user message ✓ —
  // the JSON contract must be authoritative ✓).
  const std::string prompt = buildCondensePrompt(manifest, digest);
  std::string raw = llama_->generateRaw(
      prompt, std::string(condenseContract()), std::string(kDistillRole));
  if (raw.rfind("Error:", 0) == 0 && roleFallback_) {
    // THE FALLBACK ✓ (G6 — the operator's opt-in ✓): the same policy the
    // distiller rides ✓.
    Logger::log("[memory-capture] the role pool is missing and the fallback "
                "is ON — retrying the condenser on the general pool",
                Logger::WARN, "memory-capture");
    raw = llama_->generateRaw(prompt, std::string(condenseContract()),
                              std::string());
  }
  if (raw.rfind("Error:", 0) == 0) {
    // THE ROLE POOL IS MISSING ✓ — refused ✓; NO stamp ✓ (the gate re-fires
    // after the backoff ✓ — the same shape the distiller's refusal rides ✓).
    // LOUD + honest ✓ (G6): episode-limited ✓.
    Logger::log("[memory-capture] the condenser's call was refused: " + raw +
                    " (add a provider block with \"role\": \"distill\")",
                Logger::WARN, "memory-capture");
    reportFailureInfo("memory: the condenser's call was refused — no "
                      "provider carries role=\"distill\"; the pass retries "
                      "after the backoff. Add such a provider block, or set "
                      "inference.memory_capture_role_fallback: true");
    return false;
  }
  if (raw.empty()) {
    Logger::log("[memory-capture] the condenser's call returned nothing (the "
                "pass retries after the backoff)",
                Logger::WARN, "memory-capture");
    reportFailureInfo("memory: the condenser's call returned nothing — the "
                      "pass retries after the backoff");
    return false;  // the transport failed ✓ — NO stamp ✓.
  }
  std::vector<CondenseAction> actions;
  if (!parseCondenseActions(raw, actions)) {
    // THE GATE REFUSED ✓ — stamp anyway ✓ (the no-re-loop rule ✓ — the
    // distill branch's rule ✓: a rogue endpoint must not re-fire forever ✓).
    Logger::log("[memory-capture] the condenser's output failed the action "
                "gate (the pass is dropped)",
                Logger::WARN, "memory-capture");
    reportInfo("memory: the condenser's output failed the action gate — the "
               "pass is dropped");
    stampCondenseState();
    return true;
  }
  // GUARD 1 ✓ — UNKNOWN ids are DROPPED ✓ (a hallucinated id is not a
  // crash ✓; the rest of the pass applies ✓). The resolve: the EXACT id
  // wins ✓; else a UNIQUE prefix ✓ (ambiguous → dropped ✓ — the manifest
  // shows full ids today ✓; the prefix path is the future-proofing ✓).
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
  // un-stamped rejection would re-fire the LLM every backoff cycle ✓).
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
  // APPLY ✓ — deletes via the primitive ✓ (the bands go with the record ✓
  // — Task 1 ✓); adds via the store ✓ (scope "main" ✓, provenance
  // "condense" ✓, the frozen payload carries the provenance ✓ — the same
  // shape the distiller's records ride ✓). THE COUNT IS THE TRUTH ✓ (the
  // 2026-11-18 rule ✓: a refused write is not counted ✓).
  int deleted = 0;
  int added = 0;
  int refused = 0;
  for (const auto& id : deletes)
    if (ctx_->deleteRecord(id)) ++deleted;
  for (const auto& a : actions) {
    if (a.kind != "add") continue;
    rapidjson::Document payload;
    payload.SetObject();
    payload.AddMember("source", makeString("condense", payload.GetAllocator()),
                      payload.GetAllocator());
    const std::string id = ctx_->rememberRecord(
        "main", a.fact, "condense", serializeJson(payload), a.confidence,
        a.status);
    if (id.empty()) {
      ++refused;
      continue;
    }
    ++added;
  }
  if (refused > 0) {
    Logger::log("[memory-capture] " + std::to_string(refused) +
                    " condense add(s) could NOT be written to the store",
                Logger::WARN, "memory-capture");
  }
  stampCondenseState();
  const std::string outcome =
      "condensed: " + std::to_string(deleted) + " deleted, " +
      std::to_string(added) + " added" +
      (dropped > 0 ? ", " + std::to_string(dropped) + " unknown dropped"
                   : std::string()) +
      " (manifest " + std::to_string(heads.size()) + ")";
  Logger::log("[memory-capture] " + outcome, Logger::INFO, "memory-capture");
  // THE OBSERVABILITY ✓ (G6): success CLEARS the failure episode ✓.
  failureNotified_ = false;
  // A no-op pass (nothing touched) reports to the LOG only ✓; real
  // store work still reports ✓; failures report as before ✓.
  if (deleted > 0 || added > 0) reportInfo("memory: " + outcome);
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
      // A transport failure ✓ — back off ✓ (the watermark is NOT advanced
      // ✓: the span is still undistilled ✓ and the next pass retries it ✓).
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

  // THE CONDENSE BRANCH ✓ (G1 Task 3b) — schedule-driven ✓ (Task 2's gate:
  // time + accumulation + kill switch ✓), independent of the distill
  // trigger ✓: it rides the SAME poll ✓ (the gate is two cheap reads ✓) and
  // the pass itself is rare ✓ (24h + 16 records ✓). A transport/role
  // failure or a fired veto backs the poll off ✓ (return false ✓ — the same
  // backoff the distiller rides ✓); every COMPLETED pass stamps ✓ (the
  // no-re-loop rule ✓ — no-op ✓, malformed ✓, rejected ✓).
  long long createdSince = 0;
  if (condenseGateOpen(&createdSince) && !condensePass(events)) return false;

  // THE FORCED PASS ✓ (G5 Task 7 — /distill): the flag rides the wake ✓;
  // the pass CONSUMES it ✓ (a forced pass never loops ✓). Below-trigger
  // growth + the flag = the distiller runs anyway ✓.
  const bool forced = forceDistill_.exchange(false);
  const auto growth = captureGrowth(events, watermark);
  if (!shouldDistill(growth, trigger) && !forced) return true;

  // THE FORK ✓ — the same nested facility the compaction summarizer uses ✓
  // (the compaction agent's shape ✓): one raw call ✓, no tools shipped ✓
  // (so a tool call is impossible ✓), the output gated by the schema ✓.
  // THE MANIFEST ✓ (G1 Task 4 — write-time dedup ✓): the existing records
  // (the "main" heads ✓), NEWEST-first ✓ (listRecordHeads is oldest-first ✓
  // — reversed here ✓), bounded by the seam ✓. The fetch rides HERE ✓ (the
  // trigger already fired ✓ — an idle poll pays nothing ✓).
  std::vector<ManifestRow> manifest;
  {
    const auto heads = ctx_->listRecordHeads("main");
    const long long tNow =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    for (auto it = heads.rbegin();
         it != heads.rend() && manifest.size() < kManifestMaxRows; ++it) {
      ManifestRow row;
      row.id = it->id;
      row.fact = it->fact;
      row.ageDays = it->updatedAt > 0
                        ? (int)((tNow - it->updatedAt) /
                                (1000LL * 60LL * 60LL * 24LL))
                        : 0;
      row.status = it->status;
      manifest.push_back(std::move(row));
    }
  }
  const std::string prompt = buildDistillPrompt(events, watermark, manifest);
  // THE DISTILLER'S CALL SPEC ✓ (2026-11-18 ✓ — the live run ✓): its own
  // system prompt ✓ (the raw fork's default is the compaction's neutral
  // "plain prose, no JSON" prompt ✓ and the system prompt outranks the user
  // message ✓ — the live model answered with PROSE ✓ and the gate dropped
  // the span ✓ — the fake server ignored the system prompt ✓ — a false
  // green ✓) AND the DISTILL ROLE ✓ (the role-dispatched provider pool ✓ —
  // the operator's dedicated, thinking-off endpoint ✓ — the live run's
  // distiller rode the general pool ✓, inherited `reasoning_effort: "max"` ✓
  // and timed out before its first token ✓).
  const auto spec = distillRawCallSpec();
  std::string raw = llama_->generateRaw(prompt, spec.systemPrompt, spec.role);
  if (raw.rfind("Error:", 0) == 0 && roleFallback_) {
    // THE FALLBACK ✓ (G6 — the operator's opt-in ✓): the role pool is
    // missing ✓ — the call retries on the GENERAL pool ✓ (the reservation
    // is deliberate by default ✓; the knob is the escape hatch ✓). The
    // intermediate refusal is SWALLOWED by the retry ✓ (no Info ✓ — case
    // (j) pins it ✓).
    Logger::log("[memory-capture] the role pool is missing and the fallback "
                "is ON — retrying on the general pool",
                Logger::WARN, "memory-capture");
    raw = llama_->generateRaw(prompt, spec.systemPrompt, std::string());
  }
  if (raw.rfind("Error:", 0) == 0) {
    // THE ROLE POOL IS MISSING ✓ (2026-11-18 ✓): the call was REFUSED ✓
    // (no provider carries the role ✓) — the span stays undistilled ✓ (the
    // watermark holds ✓) so the next pass retries it ✓ once the operator
    // configures the provider ✓. LOUD + honest ✓ (G6 — no silent memory
    // loss ✓): the episode-limited Info row makes it VISIBLE ✓ (the 60s
    // retry does not spam ✓).
    Logger::log("[memory-capture] the distiller's call was refused: " + raw +
                    " (add a provider block with \"role\": \"distill\")",
                Logger::WARN, "memory-capture");
    reportFailureInfo("memory: the distiller's call was refused — no "
                      "provider carries role=\"distill\"; the span stays "
                      "undistilled and retries. Add such a provider block, "
                      "or set inference.memory_capture_role_fallback: true");
    return false;
  }
  if (raw.empty()) {
    Logger::log("[memory-capture] the distiller's call returned nothing "
                "(the span is not distilled; the next pass retries it)",
                Logger::WARN, "memory-capture");
    reportFailureInfo("memory: the distiller's call returned nothing — the "
                      "span stays and retries after the backoff");
    return false;  // the transport failed ✓ — the watermark stays ✓
  }

  std::vector<DistilledRecord> records;
  if (!parseDistillRecords(raw, records)) {
    // ONE CORRECTION RETRY: the first gate failure earns one re-issue
    // carrying the addendum (the re-issue instruction + a bounded echo of
    // the unparseable response); the second failure takes the drop path.
    // A transport failure on the retry keeps the span for the next pass
    // (the same contract as the refusal/empty paths above).
    Logger::log("[memory-capture] the distiller's output failed the schema "
                "gate — one correction retry",
                Logger::WARN, "memory-capture");
    const std::string retry =
        llama_->generateRaw(prompt + "\n\n" + distillCorrectionAddendum(raw),
                            spec.systemPrompt, spec.role);
    if (retry.rfind("Error:", 0) == 0 || retry.empty()) {
      reportFailureInfo("memory: the distiller's correction retry failed — "
                        "the span stays and retries after the backoff");
      return false;
    }
    if (parseDistillRecords(retry, records)) {
      raw = std::move(retry);
    } else {
      // THE GATE REFUSED THE BODY ✓ — advance the watermark anyway ✓ (the
      // qt-irc-test rule ✓): a rogue endpoint that always answers with junk
      // must not re-distill the same span forever ✓.
      Logger::log("[memory-capture] the distiller's output failed the schema "
                  "gate twice (the span is dropped)",
                  Logger::WARN, "memory-capture");
      // NOT episode-limited ✓ — the span is dropped + the watermark moves ✓
      // (no retry loop ✓; each occurrence reports ✓).
      reportInfo("memory: the distiller's output failed the schema gate — the "
                 "span is dropped (the correction retry also failed)");
      appendWatermark(sessionId, growth.lastSeq, 0);
      return true;
    }
  }

  // THE RECORDS ✓ — the store merges a near-duplicate ✓ (the revision chain
  // ✓) and appends a new one ✓ (the frozen payload ✓).
  //
  // THE SCOPE IS "main" ✓ (the GLOBAL scope ✓ — the same default the
  // `remember` tool uses ✓): a distilled fact is a PROJECT fact ✓ (the
  // conventions ✓, the build commands ✓, the operator's preferences ✓) —
  // it must outlive the session that learned it ✓. The content-addressed
  // id means the same fact learned in two sessions collapses into one
  // chain ✓ ✓.
  // THE HONEST COUNT ✓ (2026-12-28 — the operator's live diagnosis: the
  // count treated verbatim re-emissions as new records): the row count
  // BEFORE the loop splits the writes AFTER it into NEW rows vs
  // ALREADY-KNOWN facts — the content-addressed dedup returns the
  // existing id WITHOUT a row ✓ (rememberRecord's frozen rule), so the
  // split is exact for the capture's own writes ✓ (a concurrent
  // remember-tool write inside the loop inflates "new" by one —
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
    payload.AddMember("source", makeString("distill", payload.GetAllocator()),
                      payload.GetAllocator());
    payload.AddMember("coversSeq", makeInt64(growth.lastSeq),
                      payload.GetAllocator());
    // THE COUNT IS THE TRUTH ✓ (2026-11-18 ✓ — the live defect ✓): the
    // store returns an EMPTY id when the write did NOT land ✓ — so a
    // refused write is not counted ✓ (the live run logged "distilled 6
    // record(s)" ✓ for ZERO rows ✓ because the count was unconditional ✓).
    const std::string id = ctx_->rememberRecord(
        "main", rec.fact, "distill", serializeJson(payload),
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
  // THE OBSERVABILITY ✓ (G6, AMENDED 2026-12-28 — the operator's live
  // ruling: "we shouldn't be getting all these distill messages in the
  // tui, its noise"): the AUTO pass goes QUIET (the file log carries the
  // honest count ✓); the FAILURES still report ✓ (reportFailureInfo —
  // episode-limited ✓); the FORCED pass (/distill — the operator asked
  // for it ✓) reports its outcome ✓. Success still CLEARS the failure
  // episode ✓.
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

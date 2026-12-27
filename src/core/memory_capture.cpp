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
  const auto growth = captureGrowth(events, watermark);
  if (!shouldDistill(growth, trigger)) return true;

  // THE FORK ✓ — the same nested facility the compaction summarizer uses ✓
  // (the compaction agent's shape ✓): one raw call ✓, no tools shipped ✓
  // (so a tool call is impossible ✓), the output gated by the schema ✓.
  const std::string prompt = buildDistillPrompt(events, watermark);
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
  const std::string raw = llama_->generateRaw(prompt, spec.systemPrompt, spec.role);
  if (raw.rfind("Error:", 0) == 0) {
    // THE ROLE POOL IS MISSING ✓ (2026-11-18 ✓): the call was REFUSED ✓
    // (no provider carries the role ✓) — the span stays undistilled ✓ (the
    // watermark holds ✓) so the next pass retries it ✓ once the operator
    // configures the provider ✓.
    Logger::log("[memory-capture] the distiller's call was refused: " + raw +
                    " (add a provider block with \"role\": \"distill\")",
                Logger::WARN, "memory-capture");
    return false;
  }
  if (raw.empty()) {
    Logger::log("[memory-capture] the distiller's call returned nothing "
                "(the span is not distilled; the next pass retries it)",
                Logger::WARN, "memory-capture");
    return false;  // the transport failed ✓ — the watermark stays ✓
  }

  std::vector<DistilledRecord> records;
  if (!parseDistillRecords(raw, records)) {
    // THE GATE REFUSED THE BODY ✓ — advance the watermark anyway ✓ (the
    // qt-irc-test rule ✓): a rogue endpoint that always answers with junk
    // must not re-distill the same span forever ✓.
    Logger::log("[memory-capture] the distiller's output failed the schema "
                "gate (the span is dropped)",
                Logger::WARN, "memory-capture");
    appendWatermark(sessionId, growth.lastSeq, 0);
    return true;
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
  appendWatermark(sessionId, growth.lastSeq, written);
  Logger::log("[memory-capture] distilled " + std::to_string(written) +
                  " record(s) from the log up to seq " +
                  std::to_string(growth.lastSeq),
              Logger::INFO, "memory-capture");
  return true;
}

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

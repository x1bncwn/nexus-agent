#ifndef NEXUS_MEMORY_CAPTURE_H
#define NEXUS_MEMORY_CAPTURE_H

/** @file memory_capture.h
 *  @brief The memory CAPTURE — the distiller over the finished turns.
 *
 *  A dedicated thread ✓ — joined on shutdown ✓ (the jobs-registry contract ✓)
 *  — runs the DETERMINISTIC distillation over the finished turns of the
 *  running session ✓ and writes the memory records ✓. There is NO remote
 *  model anywhere in the capture path ✓.
 *
 *  THE THREE PIECES (the pure ones live here ✓ — they are unit-testable
 *  without a DB, a network or a thread ✓):
 *
 *   1. THE TRIGGER ✓ — every ≥5K tokens of growth AND 3 tool calls since
 *      the watermark ✓.
 *   2. THE WATERMARK ✓ — THE LOG IS THE WATERMARK ✓: the last distill
 *      event's covered seq ✓. There is NO second ledger to keep in sync ✓.
 *   3. THE EXTRACTOR ✓ — memory_extract.h ✓: typed events in, records out ✓;
 *      ambiguity emits NOTHING ✓. The events before the watermark are never
 *      re-read ✓ — a fact is distilled once, not every pass ✓.
 *
 *  THREAD SAFETY: the pure functions are pure ✓. The class owns one thread ✓
 *  — it reads the log and writes the records through the SHARED
 *  ContextManager ✓ (whose mutex serializes the SQLite writes ✓). The
 *  session id is guarded by the class's own mutex ✓ (the UI thread can
 *  switch the session under the capture ✓).
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/context_compaction.h"
#include "core/json_util.h"
#include "core/session_fold.h"
#include "core/tool_output.h"

namespace nexus {

class ContextManager;
class LlamaClient;

/// The distill event's type ✓ — LOG-ONLY ✓ (the fold skips it ✓ — it never
/// reaches the model's surface ✓).
inline constexpr const char* kDistillEventType = "memory/distill";

/// One distilled record ✓ — the extractor's output item ✓.
struct DistilledRecord {
  std::string fact;            ///< the durable fact's text ✓
  double confidence = 0.5;      ///< the source tier's confidence ✓
  std::string status = "open";  ///< open / investigating / blocked / resolved ✓
};

/// The trigger ✓ — claude-code's shape ✓: every ≥5K tokens of growth AND 3
/// tool calls ✓.
struct CaptureTrigger {
  long long minTokens = 5000;
  int minToolCalls = 3;
};

/// The growth since the watermark ✓.
struct CaptureGrowth {
  long long tokens = 0;   ///< the estimated tokens of the new content ✓
  int toolCalls = 0;      ///< the tool calls since the watermark ✓
  long long lastSeq = 0;  ///< the newest event's seq ✓ (the next watermark ✓)
};

/// The watermark ✓ — the seq the last distill pass covered ✓. The LOG IS
/// THE WATERMARK ✓: the last `memory/distill` event's `coversSeq` ✓. A
/// corrupt event does not move it ✓ (a rewind to 0 would re-distill the
/// whole session ✓).
inline long long distillWatermark(const std::vector<SessionEvent>& events) {
  long long watermark = 0;
  for (const auto& ev : events) {
    if (ev.type != kDistillEventType) continue;
    long long covers = 0;
    if (!jsonNumber(ev.data, "coversSeq", covers)) continue;
    if (covers > watermark) watermark = covers;
  }
  return watermark;
}

/// The event's rendered text ✓ — the work log's line ✓.
///
/// This is the CAPTURE's rendering ✓ (the work log the distiller reads ✓),
/// not the projection's ✓ (the messages the model sees ✓ — the two differ:
/// the work log keeps the tool calls' names and arguments ✓, which the
/// model's surface does not carry as text ✓).
inline std::string captureEventText(const SessionEvent& ev) {
  rapidjson::Document root;
  if (!parseJson(ev.data, root) || !root.IsObject()) return std::string();
  if (ev.type == "tool/call") {
    return getString(root, "name") + "(" + getString(root, "arguments") + ")";
  }
  const rapidjson::Value& msg =
      root.HasMember("message") ? root["message"] : root;
  if (ev.type == "tool/result") {
    const std::string name = getString(msg, "name");
    // The tool result's BOUNDED ✓ and TEXT-ONLY ✓ shape ✓ — the binary
    // bytes never ride the work-log rendering ✓. The LOG keeps every
    // byte ✓.
    const std::string content =
        nexus::truncateToolResult(getString(msg, "content"));
    return name.empty() ? content : name + ": " + content;
  }
  std::string text;
  if (msg.IsObject() && msg.HasMember("content")) {
    const rapidjson::Value& content = msg["content"];
    if (content.IsString()) {
      text.assign(content.GetString(), content.GetStringLength());
    } else if (content.IsArray()) {
      for (const auto& block : content.GetArray()) {
        if (!block.IsObject()) continue;
        if (block.HasMember("text") && block["text"].IsString()) {
          text += std::string(block["text"].GetString(),
                              block["text"].GetStringLength());
        } else if (block.HasMember("toolCall")) {
          const rapidjson::Value& call = block["toolCall"];
          const rapidjson::Value& fn =
              (call.IsObject() && call.HasMember("function")) ? call["function"]
                                                              : call;
          text += "[tool " + getString(fn, "name") + "]";
        }
      }
    }
  }
  // THE REASONING ✓: the assistant/message event's TOP-LEVEL `reasoning`
  // member renders BEFORE the content — the work log carries the thinking
  // + the reply ✓.
  if (ev.type == "assistant/message" && root.HasMember("reasoning") &&
      root["reasoning"].IsString()) {
    const std::string r(root["reasoning"].GetString(),
                        root["reasoning"].GetStringLength());
    if (!r.empty()) text = "[thinking] " + r + "\n" + text;
  }
  return text;
}

/// The growth since the watermark ✓ — the watermark is EXCLUSIVE ✓ (the
/// events at or before it are already distilled ✓).
inline CaptureGrowth captureGrowth(const std::vector<SessionEvent>& events,
                                   long long watermark) {
  CaptureGrowth growth;
  for (const auto& ev : events) {
    if (ev.seq <= watermark) continue;
    if (ev.seq > growth.lastSeq) growth.lastSeq = ev.seq;
    if (ev.type == "tool/call") ++growth.toolCalls;
    if (ev.type != "user/message" && ev.type != "assistant/message" &&
        ev.type != "tool/call" && ev.type != "tool/result")
      continue;
    growth.tokens += nexus::estimateTokens(captureEventText(ev));
  }
  return growth;
}

/// The trigger ✓ — BOTH conditions ✓ (5K tokens of growth AND 3 tool calls ✓).
inline bool shouldDistill(const CaptureGrowth& growth,
                          const CaptureTrigger& trigger) {
  return growth.tokens >= trigger.minTokens &&
         growth.toolCalls >= trigger.minToolCalls;
}

/// The CONDENSE POLICY ✓ — the scheduling gate: time + accumulation gates
/// + the kill switch ✓. The config seam carries the knobs ✓; the
/// consolidation itself is the deterministic decider ✓
/// (memory_condense_decide.h ✓ — no LLM call ✓).
struct CondensePolicy {
  bool enabled = true;      ///< the kill switch (memory_condense ✓).
  int minHours = 24;        ///< the time gate ✓.
  int minNewRecords = 16;   ///< the accumulation gate ✓.
};

/// THE PURE GATE ✓ — OPEN when ALL THREE hold: the kill switch is on ✓,
/// the hours since lastRunAt are >= minHours ✓, and the records created
/// since lastRunAt are >= minNewRecords ✓. A NEVER-RAN store (lastRunAt
/// == 0) treats the WHOLE store as "since" ✓ — the first condense waits
/// for real accumulation (a fresh store below minNewRecords NEVER fires ✓;
/// the "never ran → open at once" reading would consolidate an empty
/// store ✗ — the plan's ruling ✓).
inline bool condenseGateOpen(long long nowMs, long long lastRunAtMs,
                             long long recordsCreatedSince,
                             const CondensePolicy& policy) {
  if (!policy.enabled) return false;
  const long long since = lastRunAtMs > 0 ? lastRunAtMs : 0;
  const long long ageHours = (nowMs - since) / (1000LL * 60LL * 60LL);
  return ageHours >= policy.minHours &&
         recordsCreatedSince >= policy.minNewRecords;
}

/// The alphanumerics in a text ✓ (the extractor's quality gate ✓).
inline int captureAlnumCount(const std::string& s) {
  int n = 0;
  for (char ch : s)
    if (std::isalnum(static_cast<unsigned char>(ch))) ++n;
  return n;
}

/// Strip a markdown fence ✓ (a carrier, not a violation ✓) and the
/// surrounding whitespace ✓.
inline std::string captureTrim(const std::string& s) {
  std::size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

/**
 * The capture thread ✓ — the distiller over the finished turns ✓.
 *
 * LIFETIME ✓: `start()` spawns the thread ✓; `stop()` signals it ✓ and
 * JOINS it ✓ — it must run BEFORE the ContextManager and the LlamaClient
 * are torn down ✓ (the raw pointers are borrowed ✓ — the join is the
 * contract ✓, exactly like the jobs registry's ✓).
 *
 * The thread is NOT copyable or movable ✓ (it owns a std::thread ✓).
 */
class MemoryCapture {
 public:
  /// The capture's dependencies ✓ — borrowed ✓ (the join contract ✓).
  MemoryCapture(ContextManager* ctx, LlamaClient* llama,
                std::string sessionId, CaptureTrigger trigger = CaptureTrigger{});
  ~MemoryCapture();

  MemoryCapture(const MemoryCapture&) = delete;
  MemoryCapture& operator=(const MemoryCapture&) = delete;

  /// Spawn the thread ✓ (idempotent ✓).
  void start();

  /// Signal the thread ✓ and JOIN it ✓ (idempotent ✓). Must run before
  /// the context manager and the llama client die ✓.
  void stop();

  /// Point the capture at another session ✓ (the UI thread's session
  /// switch ✓ — the watermark is per session ✓ because the LOG is the
  /// watermark ✓).
  void setSession(const std::string& sessionId);

  /// Is the thread running ✓?
  bool running() const { return started_.load() && !stopRequested_.load(); }

  /// The trigger's knobs ✓ (the config's seam ✓).
  void setTrigger(const CaptureTrigger& trigger);

  /// THE TEST SEAM ✓ — drives ONE pass() synchronously ✓ (the end-to-end
  /// pins call it ✓; production rides the thread ✓). Same contract ✓
  /// (false = the condense veto fired ✓). Never starts the thread ✓.
  bool passForTest() { return pass(); }

  /// THE MANUAL DISTILL VERB ✓ (G5 Task 7 — /distill): forces ONE pass
  /// over the current session NOW ✓ — the flag rides the wake ✓ (the poll
  /// loop's cv ✓); the pass CONSUMES it ✓ (a forced pass never loops ✓).
  /// Thread safety: UI → capture ✓ (atomic + cv ✓).
  void requestDistill() {
    forceDistill_.store(true);
    wakeCv_.notify_all();
  }

  /// THE INFO SINK ✓ (G6 — observability ✓): every capture outcome reports
  /// ✓ — distilled N / condensed N / rejected / veto ✓ (the failure rows
  /// are episode-limited ✓). The LlamaClient::setInfoSink shape ✓; the
  /// Agent wires it to the UI Info rows ✓ (the compaction Info's precedent
  /// ✓). THREAD CONTRACT ✓: set BEFORE start() ✓ (the same posture as the
  /// trigger/policy ✓); the sink fires on the CAPTURE thread ✓ (the
  /// Agent's wiring marshals ✓ — App::post ✓).
  using InfoSink = std::function<void(const std::string&)>;
  void setInfoSink(InfoSink sink) { infoSink_ = std::move(sink); }

  /// Set the condense policy ✓ (the config seam ✓ — Task 7 wires the
  /// LlamaConfig knobs through it ✓; mutex-guarded like the trigger ✓).
  void setCondensePolicy(const CondensePolicy& policy);

  /// The condense scheduling gate ✓ — reads the state KV (condense.last_run_at
  /// ✓ scope "main" ✓ — the state is the STORE's, not the session's ✓) and
  /// counts the records created since through the shared store ✓; returns
  /// OPEN and (optionally) the since-count (Task 3b's manifest bound ✓).
  /// Thread safety: ctx_ serializes ✓ (the capture-thread contract ✓);
  /// the policy is mutex-guarded ✓.
  bool condenseGateOpen(long long* recordsCreatedSince = nullptr);

 private:
  /// The thread's body ✓.
  void run();

  /// One capture pass ✓: the trigger ✓ → the extractor ✓ → the records ✓
  /// → the watermark ✓. Returns false ONLY on a fired condense veto ✓
  /// (the caller backs off ✓ — the distill pass is deterministic ✓ and
  /// always completes ✓).
  bool pass();

  /// One condense pass ✓ — the chain heads → the decider's delete-only
  /// actions ✓ (memory_condense_decide.h ✓ — NO LLM call ✓) → the guards
  /// (unknown-id drop ✓, the >50% whole-pass reject ✓, the backup veto ✓)
  /// → apply → stamp. Returns false ONLY on a fired veto ✓ (the caller
  /// backs off ✓, NO stamp ✓ — the gate re-fires ✓); true on every
  /// COMPLETED pass ✓ (no-op ✓ and rejected ✓ both stamp ✓: the no-re-loop
  /// rule ✓).
  bool condensePass();

  /// Stamp the condense state ✓ (condense.last_run_at = now ✓,
  /// condense.last_run_count = the store's total ✓ — the observability
  /// pair ✓; the internal-key filter keeps them out of the injection ✓).
  void stampCondenseState();

  /// Fires the Info row ✓ (when a sink is wired ✓ — G6).
  void reportInfo(const std::string& msg) {
    if (infoSink_) infoSink_(msg);
  }

  /// THE EPISODE-LIMITED failure row ✓ (G6): the FIRST failure-family
  /// report (the condense backup veto ✓) fires ✓; repeats are suppressed
  /// until a successful pass clears the flag ✓ (the 60s retry must not
  /// spam ✓).
  void reportFailureInfo(const std::string& msg) {
    if (failureNotified_) return;
    failureNotified_ = true;
    reportInfo(msg);
  }

  /// Write the watermark event ✓ (the log IS the watermark ✓) and cache
  /// the value ✓.
  void appendWatermark(const std::string& sessionId, long long coversSeq,
                       int records);

  ContextManager* ctx_;
  LlamaClient* llama_;
  mutable std::mutex sessionMutex_;
  std::string sessionId_;
  /// The watermark's in-memory CACHE ✓ (not a ledger ✓ — the log is the
  /// authority ✓ and the cache is re-read from it whenever it is cold ✓).
  long long lastWatermark_ = 0;
  /// Is the cache warm ✓? The seq space starts at 0 ✓, so "0" cannot mean
  /// "cold" ✓ — the flag says it ✓.
  bool haveWatermark_ = false;
  std::mutex triggerMutex_;
  CaptureTrigger trigger_;
  std::mutex policyMutex_;
  CondensePolicy policy_;
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> started_{false};
  /// The /distill force flag ✓ (G5 Task 7): set by requestDistill() ✓,
  /// CONSUMED by the next pass ✓ (a forced pass never loops ✓).
  std::atomic<bool> forceDistill_{false};
  /// The Info sink ✓ (G6 — set-before-start ✓; fires on the capture thread ✓).
  InfoSink infoSink_;
  /// THE EPISODE FLAG ✓ (G6): set on the first failure-family report ✓,
  /// cleared on any successful pass ✓. Capture-thread only ✓ (pass() is
  /// the sole writer/reader ✓).
  bool failureNotified_ = false;
  std::mutex wakeMutex_;
  std::condition_variable wakeCv_;
  std::thread thread_;
};

}  // namespace nexus

#endif  // NEXUS_MEMORY_CAPTURE_H

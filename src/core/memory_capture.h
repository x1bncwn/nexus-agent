#ifndef NEXUS_MEMORY_CAPTURE_H
#define NEXUS_MEMORY_CAPTURE_H

/** @file memory_capture.h
 *  @brief The memory CAPTURE — the distiller over the finished turns.
 *
 *  The 2026-11-16 memory system redesign, phase 4, task 3 (the spec §5 ✓):
 *  a dedicated thread ✓ — joined on shutdown ✓ (the jobs-registry contract ✓)
 *  — runs a specialized fork over the finished turns of the running session ✓
 *  and writes the memory records ✓.
 *
 *  THE FOUR PIECES (the pure ones live here ✓ — they are unit-testable
 *  without a DB, a network or a thread ✓):
 *
 *   1. THE TRIGGER ✓ — claude-code's shape: every ≥5K tokens of growth AND 3
 *      tool calls since the watermark ✓.
 *   2. THE WATERMARK ✓ — THE LOG IS THE WATERMARK ✓: the last distill
 *      event's covered seq ✓. There is NO second ledger to keep in sync ✓
 *      (the spec's ruling ✓).
 *   3. THE PROMPT ✓ — the code-agent WORK LOG (the operator's messages, the
 *      assistant's replies, the tool calls, the tool results ✓) plus the
 *      strict output contract ✓. The events before the watermark are never
 *      re-read ✓ — a fact is distilled once, not every pass ✓.
 *   4. THE OUTPUT GATE ✓ — the two-layer parse ✓ (qt-irc-test's contract ✓):
 *      layer 1 is structural (a JSON array ✓), layer 2 is the schema (every
 *      item carries exactly {fact, confidence, status} ✓). All-or-nothing ✓:
 *      one bad item rejects the WHOLE body ✓ (a half-parsed body is worse
 *      than none ✓). A quality gate (a fact with no alphanumerics ✓) skips
 *      the ITEM without failing the body ✓.
 *
 *  THREAD SAFETY: the pure functions are pure ✓. The class owns one thread ✓
 *  — it reads the log and writes the records through the SHARED
 *  ContextManager ✓ (whose mutex serializes the SQLite writes ✓) and makes
 *  its LLM call through the shared LlamaClient ✓ (the same nested-fork
 *  facility the compaction summarizer uses ✓). The session id is guarded by
 *  the class's own mutex ✓ (the UI thread can switch the session under the
 *  capture ✓).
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
#include "core/provider_pool.h"
#include "core/session_fold.h"
#include "core/tool_output.h"

namespace nexus {

class ContextManager;
class LlamaClient;

/// The distill event's type ✓ — LOG-ONLY ✓ (the fold skips it ✓ — it never
/// reaches the model's surface ✓).
inline constexpr const char* kDistillEventType = "memory/distill";

/// One distilled record ✓ — the distiller's output item ✓.
struct DistilledRecord {
  std::string fact;            ///< the durable fact's text ✓
  double confidence = 0.5;      ///< the model's confidence ✓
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
    // THE MODEL'S COPY ✓ — the distiller is a model too ✓: the tool
    // result's BOUNDED ✓ and TEXT-ONLY ✓ shape ✓ (the binary bytes never
    // reach an LLM ✓ — the 422 of 2026-12-11 ✓). The LOG keeps every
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
  // THE REASONING (2026-12-26 reasoning mirror, Task 5): the assistant/
  // message event's TOP-LEVEL `reasoning` member renders BEFORE the content
  // — the distiller sees the thinking + the reply (durable decisions and
  // gotchas live in the thinking; the live session's own reasoning carries
  // audit findings). The per-event cap (kCaptureEventCharCap) bounds the
  // combined text in buildDistillPrompt.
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

/// The CONDENSE POLICY ✓ — the deterministic scheduling gate (claude-code's
/// autoDream shape ✓: time + accumulation gates, the consolidation itself
/// LLM-executed — Task 3b ✓). The config seam carries the knobs (Task 7 ✓);
/// the defaults ARE the reference's ✓ (minHours 24 ✓).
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

/// The per-event cap ✓ (the work log stays bounded ✓ — one huge tool result
/// must not eat the prompt ✓).
inline constexpr std::size_t kCaptureEventCharCap = 1200;
/// The work log's cap ✓ (the prompt's whole budget ✓).
inline constexpr std::size_t kCaptureLogCharCap = 24000;

/// The distiller's contract ✓ — the code agent's durable facts ✓ (NOT the
/// chat bot's trivia ✓ — the IRC bot's distill rules do not transfer ✓:
/// a code agent's durable facts are the project's conventions ✓, the build
/// and test commands ✓, the file layout ✓, the operator's preferences ✓,
/// the decisions and their reasons ✓, and the gotchas ✓).
inline const char* captureContract() {
  return
      "You are the memory distiller for a CODING AGENT. Read the work log "
      "below and extract the DURABLE facts that will still be true next "
      "week.\n"
      "\n"
      "A durable fact is one of:\n"
      "- the project's conventions (how the code is structured, the naming, "
      "the rules that hold),\n"
      "- the build, test and lint commands, and how to run them,\n"
      "- the layout: where the important files and modules live,\n"
      "- the operator's preferences and constraints,\n"
      "- a decision AND the reason behind it,\n"
      "- a gotcha that cost time (a footgun, a provider quirk, a dead end).\n"
      "\n"
      "NOT durable: what you just did, the current task's steps, transient "
      "state, the contents of a file you read, anything that changes with "
      "the next commit.\n"
      "\n"
      "Return ONLY a JSON array. Each item is an object with exactly these "
      "three keys:\n"
      "{\"fact\": \"<one self-contained sentence>\", \"confidence\": <0..1>, "
      "\"status\": \"open\" | \"investigating\" | \"blocked\" | \"resolved\"}\n"
      "No prose, no markdown, no extra keys. An empty array [] is the right "
      "answer when nothing is durable.\n"
      "\n"
      "Every double-quote inside a fact string MUST be escaped as \\\" — or, "
      "preferred, describe code/config/JSON content in prose instead of "
      "quoting it verbatim (an unescaped quote breaks the array).\n"
      "\n"
      // THE WRITE-TIME DEDUP (G1 Task 4 ✓ — claude-code's
      // extractMemories/prompts.ts:30-33 ✓: "Check this list before writing
      // — update an existing file rather than creating a duplicate"): the
      // manifest section (buildDistillPrompt ✓) carries the existing
      // records; the contract teaches check-before-writing ✓.
      "Check the EXISTING-RECORDS list below BEFORE writing a fact: a changed "
      "fact is REVISED by writing the corrected fact as a NEW record whose "
      "text REPLACES it — never restate an existing record verbatim (the "
      "store merges near-duplicates into a revision chain; the superseded "
      "record is then deletable by a later condense pass).\n";
}

/// THE DISTILLER'S SYSTEM PROMPT ✓ (2026-11-18 ✓ — the live run ✓): the
/// system prompt outranks the user message ✓, so the shared raw fork's
/// neutral "plain prose, no JSON" prompt made the LIVE model answer with
/// PROSE ✓ and the schema gate dropped the span ✓ (the fake server ignores
/// the system prompt ✓ — a false green ✓). This one AGREES with the
/// contract ✓ — the JSON array ✓.
inline const char* distillSystemPrompt() {
  return
      "You are the memory distiller for a CODING AGENT. You read a work log "
      "and return ONLY a JSON array of the durable facts — no prose, no "
      "markdown, no commentary, no code fences. Each array item is an object "
      "with exactly three keys: \"fact\" (one self-contained sentence), "
      "\"confidence\" (a number from 0 to 1) and \"status\" (one of open, "
      "investigating, blocked, resolved). An empty array [] is the right "
      "answer when nothing is durable.";
}

/// THE DISTILLER'S ONE-SHOT CALL SPEC ✓ (2026-11-18 ✓ — the live run ✓):
/// the system prompt ✓ (the JSON contract must be authoritative ✓) AND the
/// role ✓ ("distill" ✓ — the role-dispatched provider pool ✓ — the
/// qt-irc-test port ✓: the bot's clients.json provider blocks carry a `role`
/// tag ✓ and the MemorySeedWorker dispatches to its own ✓). The role is
/// what lets the operator dedicate a fast, thinking-off endpoint to the
/// distiller ✓ — LIVE: on the general pool the distiller inherited the
/// rotation-wide `reasoning_effort: "max"` ✓, reasoned for MINUTES ✓ and the
/// 300s raw-call budget expired before the first token ✓ (no record ever
/// landed ✓).
struct RawCallSpec {
  std::string systemPrompt;  ///< the call's system message ✓
  std::string role;          ///< the provider role the call dispatches to ✓
};

/// The distiller's call spec ✓ — the JSON system prompt ✓ + the distill role ✓.
inline RawCallSpec distillRawCallSpec() {
  return RawCallSpec{std::string(distillSystemPrompt()),
                      std::string(kDistillRole)};
}

/// The manifest row ✓ — one existing record as a prompt shows it ✓. The
/// DISTILLER's write-time-dedup manifest (Task 4 ✓) and the CONDENSER's
/// manifest (Task 3a ✓) SHARE the shape ✓ (the condense header aliases it ✓).
struct ManifestRow {
  std::string id;      ///< the record's id (or prefix ✓ — the condense side
                       ///< echoes it ✓; the distiller never needs it ✓).
  std::string fact;    ///< the fact text ✓ (truncated at the prompt seam ✓).
  int ageDays = 0;     ///< the age in days ✓ — staleness is visible ✓.
  std::string status;  ///< the record's status ✓.
};

/// The manifest's bounds ✓ — the row cap + the per-fact cap ✓ (the
/// kCaptureLogCharCap pattern ✓: the prompt never grows with the store ✓).
inline constexpr std::size_t kManifestMaxRows = 64;
inline constexpr std::size_t kManifestFactCharCap = 200;

/// The prompt ✓ — the contract ✓ + the manifest (when non-empty ✓ —
/// write-time dedup ✓, Task 4: the existing records between the contract
/// and the work log ✓) + the work log ✓. An EMPTY manifest adds NO section
/// ✓ (the pre-Task-4 shape ✓).
inline std::string buildDistillPrompt(
    const std::vector<SessionEvent>& events, long long watermark,
    const std::vector<ManifestRow>& manifest = {}) {
  std::string log;
  for (const auto& ev : events) {
    if (ev.seq <= watermark) continue;
    const char* kind = nullptr;
    if (ev.type == "user/message")
      kind = "operator";
    else if (ev.type == "assistant/message")
      kind = "assistant";
    else if (ev.type == "tool/call")
      kind = "tool call";
    else if (ev.type == "tool/result")
      kind = "tool result";
    if (!kind) continue;
    std::string text = captureEventText(ev);
    if (text.empty()) continue;
    if (text.size() > kCaptureEventCharCap)
      text = text.substr(0, kCaptureEventCharCap) + "…";
    log += std::string("[") + kind + "] " + text + "\n";
    if (log.size() > kCaptureLogCharCap) {
      log += "…(the log was truncated)\n";
      break;
    }
  }
  std::string prompt = captureContract();
  if (!manifest.empty()) {
    prompt += "\n--- existing records (" + std::to_string(manifest.size()) +
              ") ---\n";
    std::size_t shown = 0;
    for (const auto& row : manifest) {
      if (shown >= kManifestMaxRows) break;
      std::string fact = row.fact;
      if (fact.size() > kManifestFactCharCap)
        fact = fact.substr(0, kManifestFactCharCap) + "...";
      prompt += "[age " + std::to_string(row.ageDays) + "d] " + fact + "\n";
      ++shown;
    }
    if (manifest.size() > shown)
      prompt += "... " + std::to_string(manifest.size() - shown) +
                " more record(s) omitted\n";
    prompt += "--- end of existing records ---\n";
  }
  prompt += "\n--- work log ---\n";
  prompt += log;
  prompt += "--- end of work log ---\n";
  return prompt;
}

/// The alphanumerics in a text ✓ (the quality gate's measure ✓).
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

/// THE OUTPUT GATE ✓ — the two-layer parse ✓.
///
/// Layer 1 ✓: the body must be a JSON ARRAY ✓.
/// Layer 2 ✓: every item must be an object with EXACTLY {fact, confidence,
/// status} ✓ — the confidence in [0,1] ✓, the status one of the four ✓.
/// All-or-nothing ✓: any violation rejects the WHOLE body ✓.
///
/// The quality gate ✓ (NOT a structural failure ✓): an item whose fact
/// carries fewer than two alphanumerics is skipped ✓ and the body stays
/// valid ✓.
///
/// Returns true when the body passed both layers ✓; `out` then holds the
/// surviving records ✓ (possibly empty ✓ — a valid "[]" is a PASS ✓).
inline bool parseDistillRecords(const std::string& raw,
                                std::vector<DistilledRecord>& out) {
  out.clear();
  std::string body = captureTrim(raw);
  const std::size_t first = body.find("```");
  if (first != std::string::npos) {
    const std::size_t last = body.rfind("```");
    if (last > first) body = body.substr(first + 3, last - first - 3);
    body = captureTrim(body);
    if (body.size() >= 4 && body.compare(0, 4, "json") == 0)
      body = captureTrim(body.substr(4));
  }
  rapidjson::Document root;
  if (!parseJson(body, root)) return false;  // layer 1
  if (!root.IsArray()) return false;         // layer 1
  std::vector<DistilledRecord> recs;
  for (const auto& item : root.GetArray()) {
    if (!item.IsObject()) return false;                           // layer 2
    if (item.MemberCount() != 3) return false;                    // layer 2
    if (!item.HasMember("fact") || !item["fact"].IsString()) return false;
    if (!item.HasMember("confidence") || !item["confidence"].IsNumber())
      return false;
    if (!item.HasMember("status") || !item["status"].IsString()) return false;
    const double confidence = item["confidence"].GetDouble();
    if (confidence < 0.0 || confidence > 1.0) return false;
    const std::string status(item["status"].GetString(),
                             item["status"].GetStringLength());
    if (status != "open" && status != "investigating" && status != "blocked" &&
        status != "resolved")
      return false;
    DistilledRecord rec;
    rec.fact = std::string(item["fact"].GetString(),
                           item["fact"].GetStringLength());
    rec.confidence = confidence;
    rec.status = status;
    if (captureAlnumCount(rec.fact) < 2) continue;  // the quality gate ✓
    recs.push_back(std::move(rec));
  }
  out = std::move(recs);
  return true;
}

/// THE CORRECTION ADDENDUM ✓ — the re-issue instruction + a bounded echo of
/// the unparseable response (the echo is the model's evidence of its own
/// escaping mistake ✓). The bound keeps the retry prompt bounded ✓ (the
/// kManifestFactCharCap pattern ✓).
inline constexpr std::size_t kDistillEchoCap = 2000;

inline std::string distillCorrectionAddendum(const std::string& raw) {
  std::string echoed = raw;
  if (echoed.size() > kDistillEchoCap)
    echoed = echoed.substr(0, kDistillEchoCap) + "…(truncated)";
  return "--- correction ---\n"
         "Your previous response could not be parsed as the required JSON "
         "array. Re-emit the records as ONE valid JSON array; each item is "
         "an object with exactly {\"fact\", \"confidence\", \"status\"}. "
         "Every double-quote inside a string value MUST be escaped as \\\" — "
         "or, preferred, describe code/config/JSON content in prose instead "
         "of quoting it verbatim. Your previous response was:\n" +
         echoed + "\n--- end of correction ---";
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
  /// (false = transport failure ✓). Never starts the thread ✓.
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
  /// ✓ — distilled N / schema-gate refused / transport-failed / role-
  /// REFUSED (episode-limited ✓) / condensed N / rejected / veto ✓. The
  /// LlamaClient::setInfoSink shape ✓; the Agent wires it to the UI Info
  /// rows ✓ (the compaction Info's precedent ✓). THREAD CONTRACT ✓: set
  /// BEFORE start() ✓ (the same posture as the trigger/policy ✓); the sink
  /// fires on the CAPTURE thread ✓ (the Agent's wiring marshals ✓ —
  /// App::post ✓).
  using InfoSink = std::function<void(const std::string&)>;
  void setInfoSink(InfoSink sink) { infoSink_ = std::move(sink); }

  /// THE ROLE-FALLBACK KNOB ✓ (G6): the distill-role reservation is
  /// deliberate by default ✓ — a missing role is LOUD + honest ✓ (the span
  /// stays undistilled, retried ✓). The operator's opt-in escape hatch ✓:
  /// ON = the refused call retries on the GENERAL pool ✓.
  void setRoleFallback(bool on) { roleFallback_ = on; }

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

  /// One capture pass ✓: the trigger ✓ → the fork ✓ → the gate ✓ → the
  /// records ✓ → the watermark ✓. Returns false on a TRANSPORT failure ✓
  /// (the caller backs off ✓ and the span stays undistilled ✓).
  bool pass();

  /// One condense pass ✓ (G1 Task 3b) — manifest → prompt → the distill-role
  /// raw call → the action gate → the guards (unknown-id drop ✓, the >50%
  /// whole-pass reject ✓, the backup veto ✓) → apply → stamp. Returns false
  /// on TRANSPORT/role failure or a fired veto ✓ (the caller backs off ✓,
  /// NO stamp ✓ — the gate re-fires ✓); true on every COMPLETED pass ✓
  /// (no-op ✓, malformed ✓, rejected ✓ — all stamp ✓: the no-re-loop rule ✓
  /// — a rogue body must not re-fire the LLM forever ✓).
  bool condensePass(const std::vector<SessionEvent>& events);

  /// Stamp the condense state ✓ (condense.last_run_at = now ✓,
  /// condense.last_run_count = the store's total ✓ — the observability
  /// pair ✓; the internal-key filter keeps them out of the injection ✓).
  void stampCondenseState();

  /// Fires the Info row ✓ (when a sink is wired ✓ — G6).
  void reportInfo(const std::string& msg) {
    if (infoSink_) infoSink_(msg);
  }

  /// THE EPISODE-LIMITED failure row ✓ (G6): the FIRST failure-family
  /// report (role refusal, transport) fires ✓; repeats are suppressed
  /// until a successful pass clears the flag ✓ (the 60s retry must not
  /// spam ✓). The gate-refusal rows are NOT episode-limited ✓ (the span
  /// is dropped + the watermark moves ✓ — no retry loop ✓).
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
  /// The role-fallback knob ✓ (G6 — the config seam carries it ✓).
  bool roleFallback_ = false;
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

#include "llama_client.h"
// PromptRequest: needed as the complete type (not just forward-declared) so
// processAsyncBatch's drain loops can stack-construct `PromptRequest req;`
// and so concurrency::receiveTimeout<PromptRequest> resolves the template.
#include "prompt_request.h"
#include "build_request_body.h"
#include "tools/tool_manager.h"
#include "tools/subagent.h"
#include "tool_call_parse.h"
#include "job_notice.h"
#include "envelope_text.h"
#include "length_cut.h"
#include "context_compaction.h"
#include "context_window.h"
#include "provider_pool.h"
#include "session_projection.h"
#include "http_retry.h"
#include "sse_adapter.h"
#include "model_catalog.h"
#include "token_accounting.h"
#include "tools/job_registry.h"
#include "core/cpu_probe.hpp"
#include "core/logger.hpp"
#include "core/steer_coalesce.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <curl/curl.h>
#include <list>
#include <sstream>
#include <fstream>
#include <map>
#include <chrono>
#include <thread>

// Valijson for JSON Schema validation of model responses
#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/jsoncpp_adapter.hpp>
#include <valijson/validation_results.hpp>
#include <valijson/validator.hpp>
#endif

namespace nexus {

/// THE REQUEST'S SHAPE, IN ONE LINE ✓ (2026-11-18 ✓ — the operator's ask
/// ✓): the message count ✓ + the roles ✓, whether the SEED reached this
/// request ✓ (the subagent handoff ✓ — the marker ✓ — with its fact count ✓
/// and whether the parent's checkpoint rode along ✓), and nothing else.
/// The child's context is the SEED + the task ✓ — a copied history would
/// show a large message count ✓ (the raw copy was removed ✓).
/// Defined below ✓ (next to the raw-call seam ✓) — declared here ✓ so the
/// SYNC path ✓ (the subagent's child ✓) can log it too ✓.
std::string requestShapeSummary(const Json::Value& messages);

static size_t WriteCallback(void* contents, size_t size, size_t nmemb, std::string* userp) {
  size_t totalSize = size * nmemb;
  userp->append((char*)contents, totalSize);
  return totalSize;
}

// === SSE streaming state + write callback ===================================
// The sync performWithRotation owns one of these per request and hands a
// pointer to buildAndStartAttempt via InflightRequest::sseState. The curl
// write callback folds every SSE event into the accumulators live so the UI
// sees reasoning + content as they arrive, and afterwards the transport
// synthesizes the non-streaming-shaped chat-completion body from the
// accumulated state — generate()'s envelope parse/nudge/tool loop is thereby
// byte-identical between streaming and non-streaming calls.
struct SseState {
  std::unique_ptr<SseAdapter> adapter;
  const LlamaClient::StreamSink* sink = nullptr;  // borrowed, outlives attempts
  std::string content;      // folded delta.content (envelope JSON under schema)
  std::string reasoning;    // folded delta.reasoning_content / delta.reasoning
  Json::Value toolCalls;    // reassembled native message.tool_calls
  Json::Value usage;        // usage object from the final chunk, if any
  bool gotDone = false;
  bool hardFail = false;
  std::string finishReason;  // folded from the terminal chunk ("length" = clipped)
  // Per-request appdata stall clock (2026-09-28): the earlier TU-global
  // watch broke under interleaved requests — a subagent child's generate()
  // on the same worker disarmed/reset the PARENT's stalled stream (the
  // 16m33s live hang). State is per-STREAM now: armedAt set at attempt
  // build; lastTouch on every visible-data delta.
  std::chrono::steady_clock::time_point armedAt{};
  std::chrono::steady_clock::time_point lastTouch{};
  // Silent-stream budget, ms — armed from Provider.stallTimeoutS at
  // attempt build (buildAndStartAttempt). BOTH zombie guards read it:
  // curl LOW_SPEED_TIME is set to the same seconds, and the appdata
  // deadline helper counts down against this. Default 60s = the
  // 2026-09-28 contract; slow-TTFB reasoning endpoints raise it.
  long long stallBudgetMs = 60000;
  // The first bytes off the wire, verbatim (bounded). The SSE callback owns
  // the bytes on a streaming attempt, so req.responseBody stays EMPTY — a
  // 4xx error body (the server's own explanation of the rejection) was
  // therefore LOST and the diagnostic printed "(empty)". This head keeps
  // that explanation available for the error path.
  std::string rawHead;

  void resetForAttempt(const std::string& adapterName) {
    adapter = makeAdapter(adapterName);
    content.clear();
    reasoning.clear();
    toolCalls = Json::Value(Json::nullValue);
    usage = Json::Value(Json::nullValue);
    gotDone = false;
    hardFail = false;
    finishReason.clear();
    rawHead.clear();
  }
};


// Fold one adapter event into the accumulating state + fire the live sink.
void foldSseEvent(nexus::SseState& s, const nexus::SseEvent& e) {
  using K = nexus::SseEvent::Kind;
  switch (e.kind) {
    case K::content_delta:
      s.content += e.content;
      if (s.sink && s.sink->onText) s.sink->onText(e.content);
      break;
    case K::reasoning_delta:
      // Observability (2026-09-26): "reasoning doesn't render" debugging
      // kept stalling on the same gap — the reply painted but nothing in
      // the log could prove whether reasoning deltas ever reached the sink
      // handoff. Log the FIRST delta of each stream (sink state + byte
      // count), never the rest: arrival is a one-shot question, volume
      // would just re-flood the log.
      if (s.reasoning.empty()) {
        Logger::log("[sse] first reasoning delta handed to sink (len=" +
                        std::to_string(e.content.size()) + " sink=" +
                        (s.sink ? (s.sink->onReasoning ? "live" : "null-cb")
                                : "null") + ")",
                    Logger::DEBUG, "llama_client");
      }
      s.reasoning += e.content;
      if (s.sink && s.sink->onReasoning) s.sink->onReasoning(e.content);
      break;

    case K::tool_call_delta: {
      // Reassemble fragments per tool index: first fragment of a call carries
      // id + name; later fragments carry only an arguments continuation.
      if (!s.toolCalls.isArray()) s.toolCalls = Json::Value(Json::arrayValue);
      int idx = e.toolIndex;
      while ((int)s.toolCalls.size() <= idx) {
        Json::Value tce;
        tce["id"] = "";
        tce["type"] = "function";
        tce["function"]["name"] = "";
        tce["function"]["arguments"] = "";
        s.toolCalls.append(tce);
      }
      Json::Value& tc = s.toolCalls[idx];
      if (!e.toolId.empty()) tc["id"] = e.toolId;
      if (!e.toolName.empty()) tc["function"]["name"] = e.toolName;
      tc["function"]["arguments"] =
          tc["function"]["arguments"].asString() + e.content;
      break;
    }
    case K::done:
      s.gotDone = true;
      if (!e.finishReason.empty()) s.finishReason = e.finishReason;
      if (!e.usage.isNull()) s.usage = e.usage;
      break;
    case K::error:
      s.hardFail = true;
      break;
  }
}

size_t SseWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* s = static_cast<nexus::SseState*>(userdata);
  const size_t n = size * nmemb;
  if (!s || !s->adapter) return 0;  // abort transfer (CURLE_WRITE_ERROR)
  // Keep the first bytes verbatim (bounded): on a non-200 the server's
  // error body arrives here — the SSE adapter cannot parse it, so without
  // this head the rejection reason is lost.
  if (s->rawHead.size() < 4096) {
    const size_t room = 4096 - s->rawHead.size();
    s->rawHead.append(ptr, std::min(room, n));
  }
  // Wire-level aliveness (2026-09-28): ANY bytes — including keepalives —
  // prove the connection is live and the generation may still be thinking.
  // The stall clock touches HERE, not on visible deltas: reasoning models
  // legitimately stream silent-thinking stretches; rotating on 60s of no
  // DELTAS killed live generations (the rotation carousel + clipped
  // replies). The true zombie (half-open socket, 08:20) produces ZERO
  // bytes — the callback never runs — and the deadline expires.
  s->lastTouch = std::chrono::steady_clock::now();
  std::vector<nexus::SseEvent> events;
  if (!s->adapter->feed(ptr, n, events)) {
    s->hardFail = true;  // caller's post-flight check triggers the fallback
    return 0;            // abort transfer
  }
  for (const auto& e : events) foldSseEvent(*s, e);
  return n;
}

// Synthesize a non-streaming-shaped chat-completion body from the folded SSE
// state so generate()'s existing parse path is reused verbatim.
// NOTE on reasoning_content: streaming already hand-carried those deltas to
// the UI via the ReasoningSink, so we do NOT re-emit reasoning_content into
// the synthesized body (that would double-publish). If reasoning_content
// shows up in the parse path below, it came from a REAL non-streaming
// request (the stream-failure fallback) and the UI should surface it.
std::string synthesizeNonStreamingBody(const nexus::SseState& s) {
  Json::Value msg;
  msg["role"] = "assistant";
  msg["content"] = s.content;                    // envelope JSON (or plain prose)
  if (s.toolCalls.isArray()) msg["tool_calls"] = s.toolCalls;
  Json::Value choice;
  choice["message"] = msg;
  choice["index"] = 0;
  if (!s.finishReason.empty()) choice["finish_reason"] = s.finishReason;
  Json::Value root;
  root["choices"] = Json::Value(Json::arrayValue);
  root["choices"].append(choice);
  if (!s.usage.isNull()) root["usage"] = s.usage;
  return nexus::serializeRequestBody(root);
}

/// Catalog provider id for this configuration: the first provider block's
/// explicit `catalog_provider`, else its `name` (the config record identity,
/// the opencode `canonical` analog). Empty = global-only lookup.
static std::string catalogProviderFor(const nexus::LlamaConfig& cfg) {
  for (const auto& p : cfg.providers) {
    if (!p.catalogProvider.empty()) return p.catalogProvider;
    if (!p.name.empty()) return p.name;
  }
  return "";
}

// Resolve a model's context window against the disk-cached catalog
// (model_catalog.*), scoped to the configured provider. On a MISS do ONE
// synchronous refresh (models.dev) and retry — cache AGE is not a valid
// miss signal (a cache refreshed days ago can lack a model released since).
// First miss costs a single small fetch per process; steady state costs
// nothing. Definition must live at THIS scope (plain nexus, same as
// init/setModel callers) so the linkage matches.
static long long resolveCatalogForModel(const std::string& model,
                                        const std::string& catalogProvider) {
  std::string err;
  return nexus::catalogResolve(
      model, catalogProvider, [&err]() {
        if (nexus::catalogRefresh("", &err)) return true;
        Logger::log("[catalog] refresh failed: " + err, Logger::WARN,
                    "llama_client");
        return false;
      });
}

namespace {
// Progress callback: any non-zero return aborts the transfer with
// CURLE_ABORTED_BY_CALLBACK — clean, immediate UI interrupt.
int cancelProgressCallback(void* self, curl_off_t, curl_off_t,
                           curl_off_t, curl_off_t) {
  auto* me = static_cast<nexus::LlamaClient*>(self);
  return me && me->isCancelRequested() ? 1 : 0;
}
}  // namespace

namespace {
constexpr long kSyncRequestTimeoutSeconds = 1800;  // 30 min — reasoning-model
                                // requests can sit unresolved for several minutes
constexpr long kListTimeoutSeconds = 30;
/// The memory block's TOKEN BUDGET ✓ (the 2026-11-16 memory system
/// redesign, phase 4 §4 ✓): the old 8192-BYTE cap became a TOKEN budget ✓
/// — the block rides the system prompt ✓ (outside the compacted span ✓),
/// so an unbounded block is a hole no compaction can close ✓. The budget
/// itself lives in context_manager.h ✓ (kMemoryInjectionTokenBudget ✓ —
/// the 65536-byte cap in tokens ✓ — the operator's ruling ✓ 2026-11-18 ✓:
/// at 2048 tokens the operator's OWN explicit facts filled it ✓ and the
/// LEARNED channel (the distilled records ✓) never rode a request ✓).
}  // namespace

// File-scope helper for error paths outside stepInflight/generate (used by
// the processAsyncBatch dispatch-loop catch handlers). Mirrors the
// makeErrorEnvelope lambdas at L1136 and L2204: wraps a plain-text message
// in the strict {messages:[{message}],tool_calls:[]} envelope so the caller
// always parses a valid envelope.
static std::string makeErrorEnvelopeString(const std::string& msg) {
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  Json::Value synth;
  synth["messages"] = Json::Value(Json::arrayValue);
  Json::Value m;
  m["message"] = msg;
  synth["messages"].append(m);
  synth["tool_calls"] = Json::Value(Json::arrayValue);
  return Json::writeString(wb, synth);
}

// Build a structured one-line HTTP diagnostic suffix for stepInflight's
// InflightHTTP branch failure paths. Otherwise the operator is flying blind —
// only seeing "CURL error: request failed" with no HTTP status,
// no curl result code, no effective URL, no response body, no request ID.
// Under kMaxInflight=4 the operator CANNOT tell from `[generate]` log entries
// alone whether two fires belong to one mid-flight request or two concurrent
// ones, so we unconditionally include `reqId` + session + `httpCode` + the
// curl_easy result code (CURLE_OK vs whatever) + the effective URL post any
// ApiKeyRotator-driven provider swap + the first 300 bytes of responseBody
// (matching the [llm-raw] snip pattern at stepInflight's ParsingReply branch).
// Returns the suffix as one string so each call site can `Logger::log("[async-http] ..." + this)`.
//
// `easy` can be null if we got here before an attempt was armed, so the URL
// is extracted defensively. Empty URL or empty body_SEIViD gets logged as
// "(none)" / "(empty)" so the operator can distinguish "curl_easy_getinfo
// failed" from "the server actually returned an empty body".
static // Transient-transport classification (2026-09-27): rotate+retry these curl
// failures through the provider pool (bounded by InflightRequest::
// transportRetries); a dead keepalive or a reset connection must not
// surface "CURL error" in the TUI. Operator cancels (ABORTED_BY_CALLBACK)
// and configuration-class failures (malformed URL, unsupported scheme)
// stay fatal.
bool isTransientCurlResult(CURLcode r) {
  switch (r) {
    case CURLE_COULDNT_CONNECT:
    case CURLE_GOT_NOTHING:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
      return true;
    default:
      return false;
  }
}

std::string httpDiagnosticSuffix(uint64_t reqId,
                                        const std::string& sessionId,
                                        long httpCode,
                                        CURLcode curlRes,
                                        CURL* easy,
                                        const std::string& responseBody) {
  char* effUrlC = nullptr;
  std::string effUrl = "(none)";
  if (easy && curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &effUrlC) == CURLE_OK
      && effUrlC) {
    effUrl = effUrlC;
    // curl owns the buffer; copy out, no free.
  }
  std::string bodySnip = responseBody;
  if (bodySnip.empty()) {
    bodySnip = "(empty)";
  } else if (bodySnip.size() > 300) {
    bodySnip = bodySnip.substr(0, 300) + "...";
  }
  return "reqId=" + std::to_string(reqId) +
         " session=" + (sessionId.empty() ? std::string("(none)") : sessionId) +
         " http=" + std::to_string(httpCode) +
         " curl=" + std::string(curl_easy_strerror(curlRes)) +
         " url=" + effUrl +
         " body[0..300]=" + bodySnip;
}

// parseJsonObject lives in envelope_text.h — the typed-parse gate: a
// JSON OBJECT is part of every structured payload's definition; scalar
// or array roots parse as FAILURE (the 2026-10-17 integer-root crash),
// while trailing content after valid JSON is TOLERATED (failIfExtra
// rejected VALID tool-call envelopes and the round died as final-turn
// with the calls lost — the 2026-10-19 premature-turn-end class).

// sanitizeAssistantProse + extractReadableAssistantText live in
// envelope_text.h — history hygiene: envelope-shaped prose NEVER
// persists as assistant text (the self-seeding loop breaker,
// 2026-10-19); clean envelopes yield the joined messages[].message
// strings; failures and raw text still record verbatim.

// Valijson-based response validation against the response_format schema.
// Returns true if the response is valid according to the schema AND passes
// structural checks (non-empty messages array, non-empty message strings).
// If valijson is not available (HAVE_VALIJSON not defined), uses only the
// structural check (original isValidEnvelope logic).
// `responseFormat` should be the full response_format object from the request
// (i.e., the value of LlamaClient::responseFormat_ which contains the
// json_schema block from schemas/default.json).
static bool validateResponseAgainstSchema(const std::string& content,
                                          const Json::Value& responseFormat) {
  // Structural check (original isValidEnvelope logic): non-empty content,
  // valid JSON object with a messages array and a tool_calls array. An empty
  // messages array is permitted ONLY when tool_calls is non-empty (a
  // tool-call-only turn — the agent is doing work, not replying in prose),
  // but a final reply must carry at least one non-empty message string.
  auto structuralCheck = [](const std::string& s) -> bool {
    if (s.empty()) return false;
    Json::Value v;
    std::istringstream es(s);
    Json::CharReaderBuilder readerBuilder;
    std::string eErrs;
    if (!Json::parseFromStream(readerBuilder, es, &v, &eErrs)) return false;
    if (!v.isObject() ||
        !v.isMember("messages") || !v["messages"].isArray() ||
        !v.isMember("tool_calls") || !v["tool_calls"].isArray()) {
      return false;
    }
    const bool hasToolCalls = !v["tool_calls"].empty();
    // Non-empty messages: every entry must carry non-whitespace text.
    bool anyMessage = false;
    for (const auto& m : v["messages"]) {
      std::string piece = m.get("message", "").asString();
      if (piece.find_first_not_of(" \t\r\n") != std::string::npos) {
        anyMessage = true;
      }
    }
    // Valid iff there is at least one real message, OR the turn is a
    // legitimate tool-call-only envelope (empty messages + tool calls).
    return anyMessage || hasToolCalls;
  };

#ifdef HAVE_VALIJSON
  // Extract the JSON Schema from response_format.json_schema.schema
  if (!responseFormat.isNull() && responseFormat.isMember("json_schema") &&
      responseFormat["json_schema"].isMember("schema")) {
    const Json::Value& schemaValue = responseFormat["json_schema"]["schema"];
    if (schemaValue.isObject()) {
      try {
        // Parse the content as JSON
        Json::Value contentValue;
        std::istringstream iss(content);
        Json::CharReaderBuilder readerBuilder;
        std::string errs;
        if (!Json::parseFromStream(readerBuilder, iss, &contentValue, &errs)) {
          return false;  // Not valid JSON
        }

        // Convert to valijson schema
        valijson::Schema valijsonSchema;
        valijson::SchemaParser parser;
        valijson::adapters::JsonCppAdapter schemaAdapter(const_cast<Json::Value&>(schemaValue));
        parser.populateSchema(schemaAdapter, valijsonSchema);

        // Validate content against schema
        valijson::adapters::JsonCppAdapter contentAdapter(const_cast<Json::Value&>(contentValue));
        valijson::ValidationResults results;
        valijson::Validator validator;
        if (!validator.validate(valijsonSchema, contentAdapter, &results)) {
          // Schema validation failed - log details for debugging
          std::string errMsg = "Schema validation failed: ";
          for (const auto& err : results) {
            errMsg += err.description + "; ";
          }
          Logger::log("[llm-schema-validation] " + errMsg, Logger::DEBUG, "llama_client");
          return false;
        }
        // Schema validation passed - NOW run structural check to ensure
        // non-empty messages array and non-empty message strings (the
        // JSON Schema in schemas/default.json allows empty arrays/strings).
        return structuralCheck(content);
      } catch (const std::exception& e) {
        Logger::log("[llm-schema-validation] Valijson exception: " + std::string(e.what()), Logger::WARN, "llama_client");
        // Valijson exception: run structural check explicitly
        return structuralCheck(content);
      }
    }
  }
  // No valijson schema available: run structural check explicitly
  return structuralCheck(content);
#else
  // HAVE_VALIJSON not defined: structural check only
  return structuralCheck(content);
#endif
}

void LlamaClient::setSystemPrompt(const std::string& prompt) {
  std::lock_guard<std::mutex> lock(mutex_);
  systemPrompt_ = prompt;
}

std::string LlamaClient::getSystemPrompt() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return systemPrompt_;
}

bool LlamaClient::loadSchema(const std::string& schemaPath) {
  std::ifstream file(schemaPath);
  if (!file.is_open()) {
    Logger::log("Cannot open schema: " + schemaPath, Logger::ERROR, "llama_client");
    return false;
  }
  Json::Value schema;
  Json::CharReaderBuilder reader;
  std::string errs;
  if (!Json::parseFromStream(reader, file, &schema, &errs)) {
    Logger::log("JSON parse error: " + errs, Logger::ERROR, "llama_client");
    return false;
  }
  std::string name = schema.get("name", "").asString();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    schemas_[name] = schema;
  }
  Logger::log("Loaded schema: " + name, Logger::INFO, "llama_client");
  return true;
}

void LlamaClient::applySchema(const std::string& schemaName) {
  // Snapshot the schema under the lock, then apply fields. We don't hold the
  // lock across setSystemPrompt (which takes it itself — non-recursive mutex).
  Json::Value schema;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = schemas_.find(schemaName);
    if (it == schemas_.end()) {
      Logger::log("Schema not found: " + schemaName, Logger::ERROR, "llama_client");
      return;
    }
    schema = it->second;
    found = true;
  }
  if (!found) return;
  if (schema.isMember("system_prompt")) {
    setSystemPrompt(schema["system_prompt"].asString());
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (schema.isMember("response_format")) {
      currentSchema_ = schemaName;
      responseFormat_ = schema["response_format"];
    }
  }
  Logger::log("Applied schema: " + schemaName, Logger::INFO, "llama_client");
}

std::string LlamaClient::listSchemas() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::stringstream ss;
  for (const auto& pair : schemas_) {
    ss << pair.first << "\n";
  }
  return ss.str();
}

void LlamaClient::clearSchema() {
  setSystemPrompt("");  // takes mutex_ itself — don't hold across this call.
  std::lock_guard<std::mutex> lock(mutex_);
  currentSchema_.clear();
  responseFormat_ = Json::Value();
}


void LlamaClient::setReplySink(ReplySink hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  replySink_ = std::move(hook);
}

void LlamaClient::setStreamSink(StreamSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  streamSink_ = std::move(sink);
}

LlamaClient::StreamSink LlamaClient::streamSinkSnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return streamSink_;
}

void LlamaClient::setToolEventSink(ToolEventSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  toolEventSink_ = std::move(sink);
}

LlamaClient::ToolEventSink LlamaClient::toolEventSinkSnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return toolEventSink_;
}

void LlamaClient::setToolManager(std::shared_ptr<ToolManager> toolManager) {
  toolManager_ = std::move(toolManager);
}

std::string LlamaClient::currentSystemPrompt() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return systemPrompt_;
}

void LlamaClient::setJobPump(JobPumpHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  jobPump_ = std::move(hook);
}

void LlamaClient::setJobFdsCollector(JobFdsHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  jobFdsHook_ = std::move(hook);
}

void LlamaClient::setJobDeadlineProvider(JobDeadlineHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  jobDeadlineHook_ = std::move(hook);
}

void LlamaClient::setSubagentPump(JobPumpHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  subagentPump_ = std::move(hook);
}

void LlamaClient::setSubagentFdsCollector(JobFdsHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  subagentFdsHook_ = std::move(hook);
}

void LlamaClient::setSubagentDeadlineProvider(JobDeadlineHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  subagentDeadlineHook_ = std::move(hook);
}

void LlamaClient::setInfoSink(InfoSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  infoSink_ = std::move(sink);
}

void LlamaClient::steer(const std::string& text) {
  steer(text, /*notice=*/false);
}

void LlamaClient::steerNotice(const std::string& text) {
  steer(text, /*notice=*/true);
}

void LlamaClient::steerNotice(const std::string& text,
                               const std::string& label) {
  steer(text, /*notice=*/true, label);
}

void LlamaClient::steer(const std::string& text, bool notice) {
  steer(text, notice, /*label=*/std::string());
}

void LlamaClient::steer(const std::string& text, bool notice,
                        const std::string& label) {
  if (text.empty()) return;
  {
    std::lock_guard<std::mutex> lk(steerMutex_);
    steerQueue_.push_back(SteerEntry{text, notice, label});
  }
  // QUEUE ONLY — never abort the in-flight request (2026-09-22, per the
  // opencode/ZCode port spec): both references admit steers and inject at
  // the NEXT REQUEST BOUNDARY (after tool settlement / at turn close); the
  // current stream always runs to completion. Our abort-based "responsive
  // steer" cut the model mid-word mid-JSON, then force-fed it the raw
  // partial — the exact corruption this queue avoids. Drains live in
  // ToolCallPending (after tool results) and ParsingReply (turn close).
}

size_t LlamaClient::steerPending() const {
  std::lock_guard<std::mutex> lk(steerMutex_);
  return steerQueue_.size();
}

void LlamaClient::emitSteerEcho(const SteerEntry& entry) {
  emitSteerEcho(entry.notice, entry.label, entry.text);
}

void LlamaClient::emitSteerEcho(bool notice, const std::string& label,
                                 const std::string& text) {
  const auto sink = infoSinkSnapshot();
  if (!sink) return;
  if (notice) {
    // THE ENVIRONMENT SPEAKING (a job/subagent settle ✓) — its own
    // one-liner, NEVER the operator's steer wording ✓ (the live report:
    // a background job's completion read as if the operator had typed it ✓).
    sink(label.empty() ? std::string("background job completed")
                       : label);
    return;
  }
  sink("steered into the turn: " + text);
}

LlamaClient::InfoSink LlamaClient::infoSinkSnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return infoSink_;
}

long long LlamaClient::getReservedContextTokens() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_.reservedContextTokens;
}

void LlamaClient::reloadTools() {
  if (toolManager_) {
    toolManager_->reload();
  }
}

bool LlamaClient::init(const LlamaConfig& config) {
  config_ = config;

  // Initialize rate limiter with default config
  // Default: 200k tokens/minute, 50 requests/minute
  LLMRateLimiter::Config rateConfig;
  rateConfig.maxTokensPerMinute = 200000.0;
  rateConfig.maxRequestsPerMinute = 50.0;
  rateConfig.initialTokens = 200000.0;
  rateConfig.warningThreshold = 0.8;
  rateConfig.reserveTokens = 1000.0;
  rateLimiter_ = std::make_unique<LLMRateLimiter>(rateConfig);

  // Seed the key rotator pool. Multi-provider path wins when present:
  // each entry is a fully-configured (url, key, model, inference-knobs)
  // Provider. Legacy single-URL/multi-key configs build a fallback pool
  // synthesizing one Provider per key, all sharing the top-level url/model
  // and inference defaults.
  rebuildKeyPool();

  // THE DISTILL ROLE'S PROVIDER ✓ (2026-11-18 ✓ — the live distiller ✓):
  // the memory distiller dispatches to the providers RESERVED for the
  // "distill" role ✓ (the bot's clients.json shape ✓). With no such
  // provider the distiller is DISABLED ✓ — say so loudly ✓ at startup ✓
  // (the capture's own refusal log is the second signal ✓).
  if (!config_.providers.empty() &&
      nexus::roleProviderPool(config_.providers, nexus::kDistillRole).empty()) {
    Logger::log("[distill] NO provider carries role=\"distill\" — the memory "
                "distiller is disabled (its calls are refused, not silently "
                "sent to the chat rotation)",
                Logger::WARN, "llama_client");
  }

  // Backfill config_.model from providers when it's still empty.
  // collectProviders() seeds the model on each Provider from the JSON
  // (falling back to top-level settings.llamaModel), but LlamaConfig::model
  // is a separate flat-copied field that arrives empty unless the bot
  // config explicitly set `inference.model` alongside provider entries.
  // Without this backfill getModel() returns empty at startup — visible
  // in @getinference and @setmodel's usage hint — while @setmodel sets
  // it directly and works from then on.
  if (config_.model.empty() && !config_.providers.empty()) {
    config_.model = config_.providers.front().model;
  }

  // Resolve the context window at startup. PRECEDENCE (strict, no silent
  // guessing): (1) the PROVIDER POOL's floor — a provider block's
  // max_context_tokens (the block names the model and the endpoint serving
  // it; the smallest declared window wins, because a rotation-wide request
  // must fit the worst endpoint); (2) an explicit
  // inference.max_context_tokens; (3) the model catalog supplies the window
  // (refreshed from models.dev on miss, cached on disk — never hardcoded in
  // code); (4) otherwise 0 = unresolved, warned loudly, never a fallback
  // number.
  {
    const std::string catalogProvider = catalogProviderFor(config_);
    const std::string where = "provider=" +
                              (catalogProvider.empty() ? std::string("<none>")
                                                       : catalogProvider) +
                              " model=" + config_.model;
    const long long cat = resolveCatalogForModel(config_.model, catalogProvider);
    const nexus::ContextWindow win = nexus::resolveContextWindow(
        config_.providers,
        config_.maxContextTokensSet ? config_.maxContextTokens : 0, cat);
    config_.maxContextTokens = win.tokens;
    config_.maxContextTokensSet = win.tokens > 0;
    if (win.tokens > 0) {
      Logger::log("[catalog] start " + where + " → context=" +
                      std::to_string(win.tokens) + " tokens (" +
                      nexus::contextWindowSourceName(win.source) +
                      (win.partialPool
                           ? "; PARTIAL POOL — some endpoints declare no "
                             "window and may enforce a smaller one"
                           : "") +
                      "; catalog " +
                      (cat > 0 ? std::to_string(cat) : std::string("n/a")) +
                      ")",
                  Logger::INFO, "llama_client");
    } else {
      Logger::log("[catalog] UNKNOWN " + where +
                      ": context window unresolved"
                      " — set a provider block's max_context_tokens or "
                      "inference.max_context_tokens",
                  Logger::WARN, "llama_client");
    }
  }

  return true;
}

// Rebuild keyRotator_ from config_.providers when non-empty (multi-provider
// path). Otherwise fall back to the legacy pool built from config_.apiKey +
// config_.apiKeys: synthesize one Provider per distinct key, all sharing the
// top-level apiUrl/model + inference settings. Providers with an empty apiUrl
// are dropped by the rotator; an empty key is kept (some local endpoints need
// no auth).
void LlamaClient::rebuildKeyPool() {
  if (!config_.providers.empty()) {
    // THE ROLE SPLIT ✓ (2026-11-18 ✓ — the live distiller ✓): the general
    // chat pool holds the providers tagged "" or "assistant" ✓; a provider
    // reserved for another role ✓ ("distill" ✓ — the bot's clients.json
    // shape ✓) does NOT ride the chat rotation ✓ — it answers that role's
    // calls only ✓. Before this, `role` was purely informational and every
    // provider (the distiller's included) shared the chat rotation ✓.
    std::vector<Provider> generalPool =
        nexus::generalProviderPool(config_.providers);
    keyRotator_.setKeys(std::move(generalPool));
    return;
  }

  // Legacy fallback: one shared endpoint, multiple keys.
  if (config_.apiUrl.empty()) {
    keyRotator_.setKeys({});
    return;
  }
  auto makeProvider = [&](const std::string& key) {
    Provider p;
    p.name = "legacy";
    p.apiUrl = config_.apiUrl;
    p.apiKey = key;
    p.model = config_.model;
    p.temperature = config_.temperature;
    p.topP = config_.topP;
    p.topK = config_.topK;
    p.maxTokens = config_.maxTokens;
    p.presencePenalty = config_.presencePenalty;
    p.repetitionPenalty = config_.repetitionPenalty;
    // All default toggles match the legacy single-provider behaviour.
    return p;
  };
  std::vector<Provider> pool;
  if (!config_.apiKey.empty()) pool.push_back(makeProvider(config_.apiKey));
  for (const auto& k : config_.apiKeys) {
    if (k.empty() || k == config_.apiKey) continue;
    pool.push_back(makeProvider(k));
  }
  keyRotator_.setKeys(std::move(pool));
}

void LlamaClient::addApiKey(const std::string& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  // Keep config_.apiKey as the active key; only set it if the pool was empty.
  if (config_.apiKey.empty()) config_.apiKey = key;
  config_.apiKeys.push_back(key);
  rebuildKeyPool();
}

bool LlamaClient::removeApiKey(const std::string& keyOrLast4) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (keyOrLast4.size() < 4) {
    // Treat as exact match.
    auto it = std::find(config_.apiKeys.begin(), config_.apiKeys.end(), keyOrLast4);
    if (it != config_.apiKeys.end()) { config_.apiKeys.erase(it); rebuildKeyPool(); return true; }
    if (config_.apiKey == keyOrLast4) { config_.apiKey.clear(); }
    return false;
  }
  // Match by last-4 (case-sensitive) across the active key and the extras.
  auto matchesTail = [&](const std::string& k) {
    return k.size() >= 4 && k.compare(k.size() - 4, 4, keyOrLast4) == 0;
  };
  bool removed = false;
  if (!config_.apiKeys.empty()) {
    auto it = std::remove_if(config_.apiKeys.begin(), config_.apiKeys.end(),
                             [&](const std::string& k) {
                               if (matchesTail(k)) { removed = true; return true; }
                               return false;
                             });
    config_.apiKeys.erase(it, config_.apiKeys.end());
  }
  if (matchesTail(config_.apiKey)) { config_.apiKey.clear(); removed = true; }
  if (removed) rebuildKeyPool();
  return removed;
}

std::vector<std::string> LlamaClient::listApiKeys() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string> all;
  if (!config_.apiKey.empty()) all.push_back(config_.apiKey);
  for (const auto& k : config_.apiKeys) {
    if (!k.empty() && std::find(all.begin(), all.end(), k) == all.end()) all.push_back(k);
  }
  return all;
}

std::size_t LlamaClient::apiKeyCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t n = config_.apiKeys.size();
  if (!config_.apiKey.empty() &&
      std::find(config_.apiKeys.begin(), config_.apiKeys.end(), config_.apiKey) == config_.apiKeys.end()) {
    ++n;
  }
  return n;
}

void LlamaClient::clearApiKeys() {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.apiKey.clear();
  config_.apiKeys.clear();
  rebuildKeyPool();
}

void LlamaClient::addProvider(const Provider& p) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.providers.push_back(p);
  rebuildKeyPool();
}

bool LlamaClient::removeProviderByIndex(std::size_t idx) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (idx >= config_.providers.size()) return false;
  config_.providers.erase(config_.providers.begin() + idx);
  rebuildKeyPool();
  return true;
}

bool LlamaClient::removeProviderByName(const std::string& name) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = std::find_if(config_.providers.begin(), config_.providers.end(),
                         [&](const Provider& p) { return p.name == name; });
  if (it == config_.providers.end()) return false;
  config_.providers.erase(it);
  rebuildKeyPool();
  return true;
}

std::vector<Provider> LlamaClient::listProviders() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_.providers;
}

std::size_t LlamaClient::providerCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_.providers.size();
}

// ----- Inference setters (runtime configurable) ----------------------------
//
// Each setter does three things under mutex_:
//   1. update the top-level config_ field (so the getter still returns what
//      the admin just set, and legacy single-key configs keep working)
//   2. when config_.providers is non-empty, propagate the value to the same
//      field on every Provider in the pool (the multi-provider path reads
//      from Provider fields in buildRequestBody, NOT from config_)
//   3. call rebuildKeyPool() to push the mutated providers into the live
//      rotator pool (setKeys copy-swaps the pool, so the rebuild is atomic)
//
// rebuildKeyPool() resets the rotator's currentIndex_ to 0 (setKeys behaviour),
// so an admin tuning @setmodel mid-traffic briefly shifts load back to the
// first provider. Acceptable for admin-driven, low-frequency commands.

void LlamaClient::setTemperature(double temp) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.temperature = temp;
  for (auto& p : config_.providers) p.temperature = temp;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setTopP(double topP) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.topP = topP;
  for (auto& p : config_.providers) p.topP = topP;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setTopK(int topK) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.topK = topK;
  for (auto& p : config_.providers) p.topK = topK;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setMaxTokens(int maxTokens) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.maxTokens = maxTokens;
  for (auto& p : config_.providers) p.maxTokens = maxTokens;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setPresencePenalty(double penalty) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.presencePenalty = penalty;
  for (auto& p : config_.providers) p.presencePenalty = penalty;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setRepetitionPenalty(double penalty) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.repetitionPenalty = penalty;
  for (auto& p : config_.providers) p.repetitionPenalty = penalty;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setFrequencyPenalty(double penalty) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.frequencyPenalty = penalty;
  for (auto& p : config_.providers) p.frequencyPenalty = penalty;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setSeed(int seed) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.seed = seed;
  for (auto& p : config_.providers) p.seed = seed;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::resetWindowPeak() {
  std::lock_guard<std::mutex> lock(mutex_);
  // THE MEASURED BASELINE DIES WITH THE SHAPE (2026-10-31): a compaction
  // replaces the covered span with a checkpoint, so the previous prompt
  // count no longer describes this context. The next request measures a
  // fresh baseline.
  promptMeasurement_ = PromptMeasurement();
  /// THE GAUGE IS THE SHAPE THE NEXT REQUEST SHIPS (operator ruling
  /// 2026-10-25: no stored historical peaks, no stacked patch points).
  /// Monotonic WITHIN a shape (noteUsage_ peaks = max on every
  /// response — no per-request movement); ONE DROP at each sanctioned
  /// shape change (session/model switch, compaction — the existing
  /// reset points), landing on the DERIVED occupancy of the new shape.
  /// A durable checkpoint changes the shape: the occupancy = the
  /// checkpoint summary + exactly the rows request-build ships
  /// (id > covers_id) — computed from the same tables, never the stale
  /// stored peak (which describes a context that no longer exists: the
  /// live "resumed with --resume, gauge still shows the uncompacted
  /// size"). No checkpoint: the shape is unchanged — the MEASURED
  /// lastInputTokens stands. Mutex order is llama→ctx (dbMutex_); no
  /// reverse path exists.
  if (ctxManager_ && !currentSessionId_.empty()) {
    ContextManager::CompactionRow ckpt;
    if (ctxManager_->latestCompaction(currentSessionId_, ckpt)) {
      long long derived = nexus::checkpointTokensEstimate(ckpt.summary);
      const auto hist =
          ctxManager_->getHistory(currentSessionId_, nexus::kHistoryFetchRows);
      long long whole = 0;  // the PRE-compaction shape (the calibration base)
      for (const auto& m : hist) {
        const long long t = nexus::estimateTokens(m.content);
        whole += t;
        if (m.id > ckpt.coversId) derived += t;
      }
      // THE CALIBRATION (2026-11-12): the derived occupancy is a chars/4
      // estimate — it is not comparable to the provider's numbers (the
      // live run read 36% where the provider counted 71%). The stored
      // peak IS the provider's own count of the pre-compaction shape, so
      // it calibrates the estimate: derived x (peak / whole). Without it
      // the gauge is wrong again on every restart (the review's finding).
      const long long peak = usageTotals_.peakWindowTokens;
      usageTotals_.peakWindowTokens = std::max(
          nexus::calibratedOccupancy(derived, whole, peak), 1LL);
      return;
    }
  }
  usageTotals_.peakWindowTokens = usageTotals_.lastInputTokens;
}

void LlamaClient::setModel(const std::string& model) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.model = model;
  for (auto& p : config_.providers) p.model = model;
  // A different model counts the same history differently (a different
  // tokenizer) — the measured baseline from the previous model says
  // nothing about this one (2026-10-31).
  promptMeasurement_ = PromptMeasurement();
  // Context window precedence (same as init, since /model and /sessions can
  // switch models live): (1) the PROVIDER POOL's floor — a provider block's
  // max_context_tokens (the block names the model and the endpoint serving
  // it; the smallest declared window wins, because a rotation-wide request
  // must fit the worst endpoint); (2) an explicit
  // inference.max_context_tokens; (3) the catalog supplies the model's
  // window (the PROVIDER's entry — e.g. nvidia's minimax-m3.1-flash is
  // 262144); (4) 0 = unresolved + loud warning. Never carry the previous
  // model's window over.
  const std::string catalogProvider = catalogProviderFor(config_);
  const std::string where = "provider=" +
                            (catalogProvider.empty() ? std::string("<none>")
                                                     : catalogProvider) +
                            " model=" + model;
  const long long cat =
      resolveCatalogForModel(model, catalogProvider);  // refresh-on-miss inside
  const nexus::ContextWindow win = nexus::resolveContextWindow(
      config_.providers,
      config_.maxContextTokensSet ? config_.maxContextTokens : 0, cat);
  config_.maxContextTokens = win.tokens;
  config_.maxContextTokensSet = win.tokens > 0;
  if (win.tokens > 0) {
    Logger::log("[catalog] " + where + " → context=" +
                    std::to_string(win.tokens) + " tokens (" +
                    nexus::contextWindowSourceName(win.source) +
                    (win.partialPool
                         ? "; PARTIAL POOL — some endpoints declare no window"
                         : "") +
                    "; catalog " +
                    (cat > 0 ? std::to_string(cat) : std::string("n/a")) + ")",
                Logger::INFO, "llama_client");
  } else {
    Logger::log("[catalog] UNKNOWN " + where +
                    ": context window unresolved; set a provider block's "
                    "max_context_tokens or inference.max_context_tokens",
                Logger::WARN, "llama_client");
  }
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setApiUrl(const std::string& url) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.apiUrl = url;
  for (auto& p : config_.providers) p.apiUrl = url;
  if (!config_.providers.empty()) rebuildKeyPool();
}

void LlamaClient::setApiKey(const std::string& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  config_.apiKey = key;
  // Legacy semantics: @setapikey updates the FIRST provider's key (or all
  // providers if the pool shares one endpoint — but to avoid surprising
  // the admin, we set the first provider only, since most multi-provider
  // configs use distinct keys per entry and "the api key" is ambiguous).
  // Use @setprovider for per-provider key updates.
  if (!config_.providers.empty()) {
    config_.providers.front().apiKey = key;
    rebuildKeyPool();
  }
}

namespace {
/// Wrap a native-mode PROSE final reply into the internal envelope shape
/// ({"messages":[{"message":<prose>}],"tool_calls":[]}) so the downstream
/// contract — agent reply extraction, history, UI settle — is unchanged
/// between native and manual tool transports (operator ruling 2026-10-16:
/// native is the industry-standard path; no model-specific machinery).
std::string proseAsEnvelope(const std::string& prose) {
  Json::Value env(Json::objectValue);
  env["messages"] = Json::Value(Json::arrayValue);
  Json::Value m(Json::objectValue);
  m["message"] = prose;
  env["messages"].append(m);
  env["tool_calls"] = Json::Value(Json::arrayValue);
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  return Json::writeString(wb, env);
}

// looksLikeToolCallEnvelope lives in envelope_text.h (the native-final
// guard: envelope-shaped content is never accepted as the prose final —
// it falls through to the manual salvage/nudge machinery).

/// The mode-aware nudge for native-tools requests whose reply carried a
/// tool-call structure as text. Manual-mode nudges teach the envelope;
/// native-mode nudges must NOT (the envelope doesn't exist on that
/// transport — teaching it re-seeds the exact confusion we're nudging
/// away from).
std::string nativeToolsNudge() {
  return "Your previous reply contained a tool call (or JSON structure) "
         "written as plain text. Do NOT write tool calls as text. Either "
         "invoke the tool through the tool-calling mechanism, or reply "
         "in plain prose for the user.";
}

/// Bound a tool result for the ToolEvent while keeping JSON-envelope
/// results VALID. The UI's per-tool formatter re-PARSES the result
/// (shell → stdout extraction, exit-code detection); a plain byte cap
/// cuts the envelope mid-JSON, the UI's parse fails, and the operator
/// sees a raw truncated dump instead of the formatted view (the live
/// 2026-10-17 report on a >8KiB git log + status shell result). JSON
/// objects get their string fields trimmed (largest first) until the
/// serialized form fits; non-JSON results byte-cap exactly as before.
std::string boundedResultPreview(const std::string& result,
                                 std::size_t cap) {
  if (result.size() <= cap) return result;
  Json::Value r;
  std::istringstream is(result);
  if (!Json::parseFromStream(Json::CharReaderBuilder(), is, &r, nullptr) ||
      !r.isObject()) {
    return result.substr(0, cap);
  }
  for (int guard = 0; guard < 8; ++guard) {
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    std::string s = Json::writeString(wb, r);
    if (s.size() <= cap) return s;
    std::string largest;
    std::size_t largestLen = 0;
    for (const std::string& k : r.getMemberNames()) {
      if (r[k].isString() && r[k].asString().size() > largestLen) {
        largest = k;
        largestLen = r[k].asString().size();
      }
    }
    if (largestLen == 0) return s;  // nothing trimmable left
    const std::size_t over = s.size() - cap;
    const std::size_t keep =
        largestLen > over + 64 ? largestLen - over - 64 : 0;
    r[largest] = r[largest].asString().substr(0, keep) + "…";
  }
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  return Json::writeString(wb, r);
}
}  // namespace

namespace {
// curl header callback: captures the value of a "Retry-After:" header into
// the `std::string` pointed to by `userptr`. curl delivers every header
// line (including the status line and the final blank line) here, so we
// must case-insensitively match the prefix and strip the trailing CRLF.
size_t retryAfterHeaderCallback(char* buffer, size_t size, size_t nitems, void* userptr) {
  const size_t len = size * nitems;
  auto* out = static_cast<std::string*>(userptr);
  if (!out || len == 0) return len;

  // Match "Retry-After:" prefix case-insensitively.
  static const char kPrefix[] = "retry-after:";
  const size_t kPrefixLen = sizeof(kPrefix) - 1;
  if (len < kPrefixLen) return len;
  for (size_t i = 0; i < kPrefixLen; ++i) {
    if (std::tolower(static_cast<unsigned char>(buffer[i])) !=
        kPrefix[i]) {
      return len; // some other header — pass through unchanged.
    }
  }
  // Value = everything after the colon up to (and excluding) the newline.
  const char* start = buffer + kPrefixLen;
  const char* end = buffer + len;
  // Strip leading whitespace.
  while (start < end && (*start == ' ' || *start == '\t')) ++start;
  // Strip trailing CR/LF (and any whitespace the server left).
  while (end > start && (end[-1] == '\r' || end[-1] == '\n' ||
                         end[-1] == ' ' || end[-1] == '\t')) {
    --end;
  }
  out->assign(start, static_cast<std::size_t>(end - start));
  return len;
}
}  // namespace

// Build the per-attempt curl_easy_setopt chain for one HTTP attempt
// against `provider`. This is the multi-handle lift of the old `perform`
// lambda body: it sets URL, headers, POSTFIELDS, WRITEDATA, HEADERDATA,
// and the static setopts (WRITEFUNCTION, SSL, CONNECTTIMEOUT, TIMEOUT,
// MAXFILESIZE, HEADERFUNCTION). Does NOT call curl_easy_perform and does
// NOT add the easy handle to any multi — caller (sync path inside
// performWithRotation, async path inside processAsyncBatch) owns the I/O
// dispatch. The built request body string is stashed on `req.requestBody`
// so curl's POSTFIELDS pointer stays valid for the duration of the
// in-flight transfer (critical in the async path, where the body outlives
// this call by definition; harmless in the sync path, where the body is
// consumed before the curl_easy_setopt-set WRITEDATA accumulates into
// req.responseBody).
//
// `tools` / `sendToolChoice` are carried on `req` — buildRequestBody
// ignores both under the manual tool-call design (see build_request_body.h)
// but they remain on the signature for caller API stability. The
// InflightRequest carries `messages` + `responseFormatSnap` + `tools` +
// `sendToolChoice` as per-request frozen snapshots; buildAndStartAttempt
// reads them and the per-attempt accumulators off `req` only.
std::string LlamaClient::buildAndStartAttempt(InflightRequest& req,
                                              const Provider& provider) {
  // Static (per-call, not per-attempt) setopts — idempotent so re-setting
  // them on every attempt is safe. In the sync path these were set once at
  // the top of performWithRotation; under the async path they need to be
  // re-applied per attempt because the same easy handle may have been
  // recycled across iterations (curl retains some option state across
  // curl_easy_perform, but curl_multi_remove_handle + curl_easy_setopt
  // chain on re-arm is the documented safe reset path).
  curl_easy_setopt(req.easy, CURLOPT_WRITEFUNCTION, WriteCallback);
  // TLS verification ON by default; a provider must explicitly opt out via
  // `insecure_skip_tls_verify` (self-signed dev endpoints only).
  curl_easy_setopt(req.easy, CURLOPT_SSL_VERIFYPEER,
                   provider.insecureSkipTlsVerify ? 0L : 1L);
  curl_easy_setopt(req.easy, CURLOPT_SSL_VERIFYHOST,
                   provider.insecureSkipTlsVerify ? 0L : 2L);
      curl_easy_setopt(req.easy, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(req.easy, CURLOPT_TIMEOUT, kSyncRequestTimeoutSeconds);
  // Body size ceiling — caps runaway responses (large file content routed
  // through the API, streaming bursts) before they OOM the WriteCallback
  // accumulator. 10MB is generous for strict-envelope JSON but stops the
  // multi-GB pathological case.
  curl_easy_setopt(req.easy, CURLOPT_MAXFILESIZE, 10L * 1024L * 1024L);
  curl_easy_setopt(req.easy, CURLOPT_HEADERFUNCTION, retryAfterHeaderCallback);
  // Cancelling: when pauseCancelDone_ is false, the cancel flag is honored
  // (kills in-flight request on CancelCurrent()).
  curl_easy_setopt(req.easy, CURLOPT_XFERINFOFUNCTION, &cancelProgressCallback);
  curl_easy_setopt(req.easy, CURLOPT_XFERINFODATA, this);
  curl_easy_setopt(req.easy, CURLOPT_NOPROGRESS, 0L);

  // Build the per-provider request body: max_tokens_param, send_top_k,
  // send_repetition_penalty, send_response_format, etc. each take effect
  // here. We rebuild on every attempt because the rotator may have moved
  // us to a different provider after a 429.
  // SSE streaming: when the caller asked for it (req.streamRequest) AND the
  // provider allows it, we ship stream:true in the body and swap the plain
  // byte-accumulator for the SSE folding callback.
  const bool wantStream =
      req.streamRequest && provider.sendStream && req.sseState != nullptr;
  Json::Value request = buildRequestBody(provider, req.messages, req.tools,
                                          req.responseFormatSnap, req.sendToolChoice,
                                          wantStream);
  // Output-budget clamp (2026-10-30): max_tokens is the OUTPUT budget, but
  // a config that sets it equal to the model's CONTEXT window makes EVERY
  // request exceed that window — the prompt tokens ride ON TOP of max_tokens
  // and NIM rejects the whole request:
  //   HTTP 400 {"details":{"type":"context_length","limit":262144,
  //                         "actual":262324}}
  // The window is resolved at runtime (catalog), so clamp here — where both
  // numbers are known — instead of failing every turn. The operator's fix
  // (max_tokens=65536) stays in the config; this is the guard rail.
  if (req.cfgSnap.maxContextTokens > 0) {
    int promptTokens = 0;
    for (const auto& m : req.messages) {
      if (m.isObject() && m["content"].isString())
        promptTokens += nexus::estimateTokens(m["content"].asString());
    }
    if (req.tools.isArray() && !req.tools.empty()) {
      Json::StreamWriterBuilder wb;
      wb["indentation"] = "";
      promptTokens += nexus::estimateTokens(Json::writeString(wb, req.tools));
    }
    // Headroom for the estimate's error (chars/4 under-counts dense text).
    const int room = nexus::clampOutputBudget(provider.maxTokens,
                                              req.cfgSnap.maxContextTokens,
                                              promptTokens);
    const std::string maxName = provider.maxTokensParam.empty()
                                    ? std::string("max_tokens")
                                    : provider.maxTokensParam;
    if (room < provider.maxTokens && request.isMember(maxName) &&
        request[maxName].asInt() > room) {
      Logger::log("[request-build] clamped " + maxName + " " +
                      std::to_string(request[maxName].asInt()) + " -> " +
                      std::to_string(room) + " (context " +
                      std::to_string(req.cfgSnap.maxContextTokens) +
                      ", prompt ~" + std::to_string(promptTokens) + " tokens)",
                  Logger::WARN, "llama_client");
      request[maxName] = room;
    }
  }
  // serializeRequestBody pins indentation + precision (see build_request_body.h
  // — jsoncpp's default 17-significant-digit output writes 0.95 as
  // "0.94999999999999996", which OpenRouter's Stealth upstream 400'd on).
  std::string body = nexus::serializeRequestBody(request);

  // ----- Env-gated request dump (repro aid) --------------------------------
  // Set LLAMA_DUMP_REQUEST_DIR to a writable directory and every outgoing
  // attempt's exact body lands there as req-<reqId>-<seq>.json — feed it back
  // to curl verbatim (`curl -H auth... --data @file`) to reproduce a server-
  // side rejection byte-for-byte instead of approximating payloads by hand.
  {
    static const char* dumpDir = std::getenv("LLAMA_DUMP_REQUEST_DIR");
    if (dumpDir && *dumpDir) {
      static std::atomic<unsigned long> dumpSeq{0};
      std::string path = std::string(dumpDir) + "/req-" +
                         std::to_string(req.reqId) + "-" +
                         std::to_string(dumpSeq.fetch_add(1)) + ".json";
      std::ofstream df(path, std::ios::binary | std::ios::trunc);
      if (df) {
        df << body;
        Logger::log("[generate] dumped request body to " + path,
                    Logger::DEBUG, "llama_client");
      } else {
        Logger::log("[generate] LLAMA_DUMP_REQUEST_DIR set but cannot write " +
                        path, Logger::WARN, "llama_client");
      }
    }
  }
  // -----

  // ----- DEBUG: log whether response_format is actually in the shipped
  // body. If `response_format` is missing from `body`, the model can emit
  // free-form text — that's the "broke format" symptom.
  {
    bool has_rf = request.isMember("response_format");
    std::string rf_summary;
    if (has_rf) {
      const Json::Value& rf = request["response_format"];
      rf_summary = "type=" + rf.get("type", "").asString() +
                   " strict=" + (rf.isMember("json_schema")
                                     ? (rf["json_schema"].get("strict", false).asBool() ? "true" : "false")
                                     : "no-json_schema");
    } else {
      rf_summary = "MISSING";
    }
    Logger::log("[generate] endpoint=" + provider.apiUrl +
                " model=" + provider.model +
                " body_len=" + std::to_string(body.size()) +
                " response_format=" + rf_summary,
                Logger::DEBUG, "llama_client");
  }
  // -----

  // Point the handle at THIS provider's endpoint. (The caller no longer
  // pins CURLOPT_URL — that was a single-endpoint assumption.)
  curl_easy_setopt(req.easy, CURLOPT_URL, provider.apiUrl.c_str());

  // Rebuild headers fresh: free any prior list, append Content-Type + the
  // current provider's Authorization header. The slist anchor is stashed on
  // req.attemptHeaders so the post-I/O dispatch caller (sync path inside
  // performWithRotation's retry loop; async path inside processAsyncBatch's
  // completion handler) can curl_slist_free_all + reset CURLOPT_HTTPHEADER
  // once the request has actually gone out. We must NOT free the list here
  // — curl borrows the pointer until the transfer completes.
  if (req.attemptHeaders) {
    curl_slist_free_all(req.attemptHeaders);
    req.attemptHeaders = nullptr;
  }
  req.attemptHeaders = curl_slist_append(req.attemptHeaders,
                                          "Content-Type: application/json");
  if (!provider.apiKey.empty()) {
    std::string authHeader = "Authorization: Bearer " + provider.apiKey;
    req.attemptHeaders = curl_slist_append(req.attemptHeaders, authHeader.c_str());
  }
  curl_easy_setopt(req.easy, CURLOPT_HTTPHEADER, req.attemptHeaders);
  // Stash the body on the request so POSTFIELDS stays valid for the
  // in-flight transfer (async: outlives this call; sync: lifetime equals
  // the curl_easy_perform window, same as the prior local-string body).
  req.requestBody = std::move(body);
  curl_easy_setopt(req.easy, CURLOPT_POSTFIELDS, req.requestBody.c_str());

  // Capture Retry-After for THIS attempt only.
  req.retryAfterThisAttempt.clear();
  curl_easy_setopt(req.easy, CURLOPT_HEADERDATA, &req.retryAfterThisAttempt);

  // Per-attempt response accumulator. We reset + bind fresh on every
  // attempt so a re-armament (tool iteration, 429 retry, nudge) doesn't
  // concatenate a stale prior-attempt body into the new response.
  //
  // SSE branch: with wantStream the accumulate target is the SseState's
  // folding callback instead of the plain string accumulator.
  if (wantStream) {
    if (req.sseState) req.sseState->resetForAttempt(provider.sseAdapter);
    curl_easy_setopt(req.easy, CURLOPT_WRITEFUNCTION, SseWriteCallback);
    curl_easy_setopt(req.easy, CURLOPT_WRITEDATA, req.sseState);
    // Zombie-stream guard (live NIM incident 2026-09-26: stream delivered
    // one 3-byte delta then zero bytes for 7.5+ min while curl sat on a
    // half-killed socket — LB idle-kills mid-generation; CURLOPT_TIMEOUT is
    // a TOTAL cap (1800s) so it never fires mid-stream). LOW_SPEED_* aborts
    // when the transfer drops below 1 byte/s for Provider::stallTimeoutS
    // seconds (default 60; NIM reasoning TTFB is minute-scale true silence
    // — 2026-10-15 live profile: 55-70s+ to first byte, so the endpoint
    // config raises it or the guard rotates live generations away).
    // STREAMING-ONLY: a non-streaming reasoning request legitimately sits
    // at zero bytes for minutes while the model thinks, then delivers the
    // whole body at once — applying the guard there would falsely kill
    // healthy long requests. Reset to 0 on the else-branch: the easy
    // handle is recycled across attempts (sync fallback, 429 rotate,
    // tool-iteration re-arm), and a stale low-speed cap leaking into a
    // plain attempt would abort it at 60s of a legit pause. Single-flight
    // cap on the rotator side (below).
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_TIME,
                     (long)std::max(1, provider.stallTimeoutS));
    // Per-request appdata watch (see SseState): keepalives defeat the
    // LOW_SPEED byte counter; visible-data arrival is the honest stall
    // signal. State on the REQUEST, not the TU — children interleave.
    // stallBudgetMs mirrors the LOW_SPEED seconds above (same provider
    // knob) so both guards fire on the same silence budget.
    req.sseState->armedAt = std::chrono::steady_clock::now();
    req.sseState->lastTouch = req.sseState->armedAt;
    req.sseState->stallBudgetMs =
        (long long)std::max(1, provider.stallTimeoutS) * 1000;
  } else {
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_LIMIT, 0L);
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_TIME, 0L);
    req.responseBody.clear();
    curl_easy_setopt(req.easy, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(req.easy, CURLOPT_WRITEDATA, &req.responseBody);
  }

  // The per-attempt header list (`hdrs`) is owned by curl after
  // CURLOPT_HTTPHEADER — the caller frees it after the I/O dispatch
  // completes (sync: after curl_easy_perform; async: after
  // curl_multi_remove_handle on a completion event) by resetting
  // CURLOPT_HTTPHEADER to nullptr, which releases the bound list. We do
  // NOT free it here (the list must survive until curl's request is sent).
  return req.requestBody;
}

// Drive one HTTP request through the rotator's retry policy. See header for
// the contract. Must be called WITHOUT mutex_ held (curl_easy_perform blocks).
LlamaClient::RetryResult LlamaClient::performWithRotation(CURL* curl,
                                                            const Json::Value& messages,
                                                            const Json::Value& tools,
                                                            const Json::Value& responseFormat,
                                                            bool sendToolChoice,
                                                            bool stream,
                                                            const ApiKeyRotator* altRotator) {
  // WHICH ROTATOR BACKS THIS CALL ✓ (the qt-irc-test port ✓): the
  // role-filtered `altRotator` ✓ (the distiller's own pool ✓) or the
  // global chat rotator ✓. The selected rotator owns the retry loop ✓ —
  // the global one stays untouched ✓, so a background distill call never
  // disturbs the chat rotation's round-robin ✓.
  ApiKeyRotator* rotator = altRotator ? const_cast<ApiKeyRotator*>(altRotator)
                                      : &keyRotator_;
  rotator->reset(); // fresh logical request
  const StreamSink sinkSnap = streamSinkSnapshot();

  // Cache static setopts once. buildAndStartAttempt re-applies them per
  // attempt (idempotent for sync usage), but the WRITEFUNCTION + SSL +
  // CONNECTTIMEOUT + TIMEOUT + MAXFILESIZE + HEADERFUNCTION setopts are
  // stable for the life of this call. Setting them once here keeps the
  // per-attempt work in buildAndStartAttempt to a minimum, then the
  // helper re-applies them defensively (matches its async-call contract
  // where the same easy handle may be recycled across iterations).
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
  curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, 10L * 1024L * 1024L);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, retryAfterHeaderCallback);

  // Carrier for the per-attempt state that buildAndStartAttempt needs to
  // touch. We do NOT populate the original PromptRequest fields (prompt) —
  // this synchronous path doesn't collect them; the async loop owns that
  // integration. We DO populate
  // the fields buildAndStartAttempt reads/writes: easy (the caller's curl
  // handle), messages (snapshot from the args), responseFormatSnap
  // (snapshot), tools/sendToolChoice (no-op carry under the manual
  // tool-call design but plumbed for parity), plus the per-attempt scratch
  // responseBody / retryAfterThisAttempt / attemptHeaders fields the helper
  // binds to the easy handle. The carrier is destroyed at function exit
  // — its destructor runs no curl cleanup (easy is the caller's handle,
  // not ours), so dropping it is just field teardown.
  InflightRequest reqCarrier;
  reqCarrier.easy = curl;
  reqCarrier.messages = messages;
  reqCarrier.responseFormatSnap = responseFormat;
  reqCarrier.tools = tools;
  reqCarrier.sendToolChoice = sendToolChoice;

  // Streaming state: owned here (stack), borrowed by the carrier each attempt.
  // buildAndStartAttempt picks SseWriteCallback iff streamRequest &&
  // provider.sendStream; after the transfer we fold the SSE stream into a
  // synthesized non-streaming-shaped body so the caller's parse path is
  // unchanged.
  SseState sse;
  sse.sink = &sinkSnap;
  reqCarrier.sseState = &sse;
  reqCarrier.streamRequest = stream;

  bool nativeToolsShipped = false;  // set per attempt by perform()

  auto perform = [&](const Provider& provider) -> HttpAttemptResult {
    const bool streamAttempt =
        reqCarrier.streamRequest && provider.sendStream;
    // Native-mode bookkeeping: the LAST attempt's value is what served
    // the final body (rotation overwrites per attempt; the synthesized
    // non-streaming retry at §5d uses the same provider flags).
    nativeToolsShipped =
        provider.sendNativeTools && tools.isArray() && !tools.empty();
    // buildAndStartAttempt sets URL, headers, POSTFIELDS, WRITEDATA,
    // HEADERDATA, plus the static setopts (WRITEFUNCTION, SSL, etc.).
    // It stashes the per-attempt body + header-list + response
    // accumulators on reqCarrier; we read them off after curl_easy_perform.
    buildAndStartAttempt(reqCarrier, provider);

    CURLcode curlRes = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    // Free the per-attempt header list (curl copied the strings; the
    // request has now been sent so the slist is safe to release). Detach
    // from the easy handle so a stale pointer can't survive the next
    // attempt's fresh append inside buildAndStartAttempt.
    curl_slist_free_all(reqCarrier.attemptHeaders);
    reqCarrier.attemptHeaders = nullptr;
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);

    HttpAttemptResult result;
    result.httpCode = httpCode;
    result.body = std::move(reqCarrier.responseBody);
    result.retryAfterHeader = reqCarrier.retryAfterThisAttempt;
    // A streaming attempt never fills responseBody (the SSE callback owns
    // the bytes), so the server's own rejection reason was lost and the
    // diagnostic printed "(empty)". Fall back to the raw wire head.
    if (result.body.empty() && httpCode != 200 && !sse.rawHead.empty())
      result.body = sse.rawHead;

    if (streamAttempt) {
      // Flush the adapter's trailing partial frame (some servers end without
      // a final newline / [DONE]).
      for (const auto& e : sse.adapter->finish()) foldSseEvent(sse, e);

      char* ct = nullptr;
      curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
      bool usable = (curlRes == CURLE_OK) && httpCode == 200 &&
                    !sse.hardFail &&
                    sse.adapter->accepts((int)httpCode, ct ? ct : "");
      // 429/5xx are NOT "stream unusable" — they are transient and must flow
      // back through driveHttpRetry's rotation loop as a streaming retry.
      // Downgrading them to a non-streaming retry here would abandon
      // streaming for the whole turn and kill live reasoning/content deltas.
      const bool transientHttp = (httpCode == 429 || httpCode == 500 ||
                                  httpCode == 502 || httpCode == 503 ||
                                  httpCode == 504);
      if (usable) {
        result.body = synthesizeNonStreamingBody(sse);
      } else if (transientHttp) {
        // Leave result.body as the accumulate (empty/partial) body; the
        // outcome below is RateLimited429/Retryable5xx, which driveHttpRetry
        // consumes and retries — the next attempt is a stream again.
        result.body.clear();
      } else {
        // §5d fallback: the endpoint genuinely can't stream (bad response
        // format, adapter rejection, hard parse failure) — one non-streaming
        // retry with a local provider copy, transparent to the caller. The
        // SSE-side deltas already surfaced just get re-shown when the
        // retried (full-body) result is parsed.
        Logger::log("[sse] stream attempt unusable (curlRes=" +
                        std::to_string((int)curlRes) + " http=" +
                        std::to_string(httpCode) + " hardFail=" +
                        (sse.hardFail ? "1" : "0") + ") — non-streaming retry",
                    Logger::WARN, "llama_client");
        Provider nonStream = provider;
        nonStream.sendStream = false;
        reqCarrier.streamRequest = false;
        buildAndStartAttempt(reqCarrier, nonStream);
        CURLcode curlRes2 = curl_easy_perform(curl);
        long httpCode2 = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode2);
        curl_slist_free_all(reqCarrier.attemptHeaders);
        reqCarrier.attemptHeaders = nullptr;
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
        // Feeling-streaming again for the NEXT logical attempt.
        reqCarrier.streamRequest = stream;
        curlRes = curlRes2;
        httpCode = httpCode2;
        result.httpCode = httpCode;
        result.retryAfterHeader = reqCarrier.retryAfterThisAttempt;
        result.body = std::move(reqCarrier.responseBody);
      }
    }

    if (curlRes != CURLE_OK) {
      // Transport error. Transient classes (dead keepalive, reset/refused
      // connection, TLS blip, DNS) rotate like 429/5xx (2026-09-27: a
      // transport hiccup must not surface "CURL error" in the TUI); the
      // sync retry loop's backoff driver bounds them by attempt count,
      // and an exhausted pool still lands on the honest envelope.
      // Cancel + config-class failures stay non-retryable.
      result.outcome = isTransientCurlResult(curlRes)
                           ? HttpAttemptOutcome::Retryable5xx
                           : HttpAttemptOutcome::NonRetryableError;
      if (result.outcome == HttpAttemptOutcome::Retryable5xx) {
        Logger::log("[http-retry] transient transport curl=" +
                        std::to_string((int)curlRes) + " (" +
                        std::string(curl_easy_strerror(curlRes)) +
                        ") — rotating",
                    Logger::INFO, "llama_client");
      }
      return result;
    }
    if (httpCode == 200) {
      result.outcome = HttpAttemptOutcome::Success;
    } else if (httpCode == 429) {
      result.outcome = HttpAttemptOutcome::RateLimited429;
      if (!rateLimiter_) {
        // No internal rate limiter around to record; nothing to do here.
      } else {
        // Feed the parser/limiter a best-effort hint. We don't have the
        // x-rate-limit-* headers here (would need a richer header callback),
        // so pass empty strings; the limiter falls back to Retry-After.
        std::string empty;
        rateLimiter_->handleRateLimitResponse(httpCode, result.retryAfterHeader,
                                              empty, empty);
      }
    } else if (httpCode == 500 || httpCode == 502 ||
               httpCode == 503 || httpCode == 504) {
      result.outcome = HttpAttemptOutcome::Retryable5xx;
    } else {
      // A 400 with a context-length overflow body is ACTIONABLE — it tells
      // us exactly what to shrink. classify it distinctly: the retry loops
      // (sync + async) can then run ONE salvage compaction pass and retry.
      if (httpCode == 400 &&
          nexus::isContextLengthOverflow(httpCode, result.body)) {
        result.outcome = HttpAttemptOutcome::ContextExceeded;
      } else {
        result.outcome = HttpAttemptOutcome::NonRetryableError;
      }
    }
    return result;
  };

  auto sleepFor = [](std::chrono::milliseconds d) {
    std::this_thread::sleep_for(d);
  };

  // Retry budget for the rotator-driven 429/5xx loop within ONE logical
  // request. With a 2-key pool, maxAttempts=4 lets the loop try each key
  // twice with one fallback sleep in between — fine when NIM's 429 windows
  // are sub-minute, but useless when NIM enforces a longer quota cooldown
  // (we observed sustained 429s with no Retry-After header today). Bumped
  // to 10 so the loop has ~5 full rotations + 4 sleeps to land a slot
  // when NIM's window opens.
  //
  // fallbackRetryAfter: sleep duration when the 429 carries NO Retry-After
  // header (NIM's typical behaviour — its 429 body is just
  // {"status":429,"title":"Too Many Requests"} with no rate-limit hints).
  // 15s spreads our fallback retry attempts enough that a per-minute
  // quota window is likely to refresh between attempts.
  constexpr std::size_t kMaxAttempts = 10;
  constexpr auto kFallbackRetryAfter = std::chrono::milliseconds(15000);

  HttpAttemptResult final =
      driveHttpRetry(perform, *rotator, sleepFor, kMaxAttempts,
                     kFallbackRetryAfter);

  if (final.outcome == HttpAttemptOutcome::Success) {
    // Round-robin: bump currentIndex_ so the next logical request starts on
    // the next provider. Caller-friendly — the rotator stays ready for the
    // next request with no extra bookkeeping. reset() is harmless here
    // because advanceForNextRequest() doesn't touch triedSinceReset_.
    rotator->advanceForNextRequest();
  } else {
    // Terminal non-429/5xx outcomes or exhausted retries: clear rotation
    // bookkeeping so the next request starts fresh.
    rotator->reset();
  }

  RetryResult out;
  out.httpCode = final.httpCode;
  out.body = std::move(final.body);
  out.nativeToolsShipped = nativeToolsShipped;
  // We don't surface the curl result code here because the caller already
  // holds the response body + HTTP code; transport errors are reflected as a
  // zero httpCode with an empty body, which the caller already handles.
  out.curlRes = CURLE_OK;
  return out;
}

// Rate limiting methods
void LlamaClient::setRateLimiterConfig(const LLMRateLimiter::Config& config) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rateLimiter_) {
    rateLimiter_->updateConfig(config);
  }
}

LLMRateLimiter::Config LlamaClient::getRateLimiterConfig() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rateLimiter_) {
    return rateLimiter_->getConfig();
  }
  return LLMRateLimiter::Config{};
}

LLMRateLimiter::RateLimitStatus LlamaClient::getRateLimitStatus() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rateLimiter_) {
    return rateLimiter_->getStatus();
  }
  return LLMRateLimiter::RateLimitStatus{};
}

void LlamaClient::resetRateLimiter() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rateLimiter_) {
    rateLimiter_->reset();
  }
}

// GET <modelsUrl>/models to enumerate the catalog a provider exposes.
// Handled without the strict response_format and without the tool envelope;
// body parse is a flat {"data":[{id,...}]} with each `id` promoted to the
// caller's list.
std::vector<std::string> LlamaClient::listModels() {
  std::vector<std::string> out;
  std::string modelsUrl;
  std::string apiKey;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_.providers.empty()) {
      if (config_.apiUrl.empty() || config_.apiKey.empty()) return out;
      modelsUrl = config_.apiUrl;
      apiKey = config_.apiKey;
    } else {
      // Use the first provider in the pool — same rotation target a chat call
      // would start from. Trailing path suffixes already point at
      // /chat/completions; just swap in /models.
      modelsUrl = config_.providers[0].apiUrl;
      apiKey = config_.providers[0].apiKey;
    }
  }
  auto pos = modelsUrl.find("/v1/chat/completions");
  if (pos != std::string::npos) modelsUrl.replace(pos, 20, "/v1/models");
  else if (modelsUrl.back() != '/') modelsUrl += "/models";
  else modelsUrl += "models";

  CURL* curl = curl_easy_init();
  if (!curl) return out;
  std::string body;
  curl_easy_setopt(curl, CURLOPT_URL, modelsUrl.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, nullptr);

  curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Accept: application/json");
  if (!apiKey.empty()) {
    std::string auth = "Authorization: Bearer " + apiKey;
    headers = curl_slist_append(headers, auth.c_str());
  }
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

  CURLcode curlRes = curl_easy_perform(curl);
  long long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);

  if (curlRes != CURLE_OK || code != 200) {
    Logger::log("listModels: HTTP " + std::to_string(code) + " body: " +
                    (body.size() > 200 ? body.substr(0, 200) + "..." : body),
                Logger::WARN, "llama_client");
    return out;
  }

  Json::Value root;
  if (!parseJsonObject(body, root)) return out;
  if (root.isMember("data") && root["data"].isArray()) {
    for (const auto& m : root["data"]) {
      if (m.isMember("id") && m["id"].isString())
        out.push_back(m["id"].asString());
    }
  }
  return out;
}

long long LlamaClient::measuredOccupancyFloor(
    const std::vector<nexus::CompactionMsg>& history) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (promptMeasurement_.promptTokens <= 0) return -1;
  // A measurement belongs to ONE session and ONE model: another session's
  // or another model's count says nothing about this prompt (and a
  // different tokenizer counts differently).
  if (promptMeasurement_.sessionId != currentSessionId_) return -1;
  if (!promptMeasurement_.model.empty() && !config_.model.empty() &&
      promptMeasurement_.model != config_.model)
    return -1;
  return nexus::measuredOccupancy(promptMeasurement_.promptTokens,
                                  promptMeasurement_.anchorRowId, history);
}

void LlamaClient::noteUsage_(const Json::Value& root, long long anchorRowId,
                              const std::string& sessionId,
                              const std::string& model) {
  if (!root.isMember("usage")) return;
  const Json::Value& usage = root["usage"];
  // The usage payload is BY DEFINITION an object (the typed-parse
  // contract): a scalar/array usage field from a broken provider
  // response must not reach the member access below.
  if (!usage.isObject()) return;
  const long long in = usage.get("prompt_tokens", 0).asLargestInt();
  const long long out = usage.get("completion_tokens", 0).asLargestInt();
  // Cached prefix: see token_accounting.h — `uncachedInput` is the real
  // per-turn growth; subtracting the cache hit keeps the status-bar context
  // gauge from running away as the model re-reads a growing history.
  const TokenAccounting acct = accountUsage(usage);
  std::lock_guard<std::mutex> lock(mutex_);
  // THE MEASURED PROMPT BASELINE (2026-10-31): the provider's own prompt
  // count, anchored to the newest history row this request shipped. The
  // next turn's compaction floor is this count + the rows appended since
  // (the chars/4 estimate alone under-counts dense text by ~28%).
  // The anchor must be a REAL row (row ids start at 1): an anchor of 0
  // stored a measurement whose floor counted the whole history on top of
  // the provider's count (the audit's finding, 2026-11-12).
  if (in > 0 && anchorRowId > 0 && !sessionId.empty()) {
    promptMeasurement_.promptTokens = in;
    promptMeasurement_.anchorRowId = anchorRowId;
    promptMeasurement_.sessionId = sessionId;
    promptMeasurement_.model = model;
  }
  usageTotals_.lastInputTokens = acct.uncachedInput;
  usageTotals_.lastOutputTokens = out;
  usageTotals_.lastCacheReadTokens = acct.cacheRead;
  usageTotals_.inputTokens += acct.uncachedInput;
  usageTotals_.outputTokens += out;
  const long long window = usageTotals_.lastInputTokens +
                           usageTotals_.lastCacheReadTokens;
  if (window > usageTotals_.peakWindowTokens)
    usageTotals_.peakWindowTokens = window;
  if (rateLimiter_) {
    LLMRateLimiter::TokenUsage tokenUsage;
    tokenUsage.inputTokens = in;  // rate limiter still bills the full prompt
    tokenUsage.outputTokens = out;
    tokenUsage.cacheReadTokens = acct.cacheRead;
    rateLimiter_->recordUsage(tokenUsage);
  }
  // Persist a per-session snapshot (agent_memory KV, session-scoped) so a
  // restarted/resumed session's gauge shows the last-known real occupancy
  // instead of 0 — see seedUsageTotals() and agent.cpp setSession().
  // NOTE: we hold mutex_ here, but ContextManager has its own lock and never
  // calls back into LlamaClient, so no deadlock cycle.
  persistUsageSnapshot(currentSessionId_);
}

/// THE USAGE SNAPSHOT PERSISTENCE (the gauge's durable twin ✓).
///
/// Called after every request's usage ✓ AND after every compaction ✓ — the
/// compaction RESETS the gauge ✓ (the new shape's occupancy ✓) and the
/// snapshot must follow ✓: otherwise a restart seeds the PRE-compaction
/// peak ✓ (the operator's live report: the gauge read 6% right after the
/// compaction ✓ and 66% again after --resume ✓).
///
/// THE CALLER HOLDS mutex_ ✓ (noteUsage_ ✓ and the compaction's gauge
/// block ✓ — a nested lock would deadlock ✓).
void LlamaClient::persistUsageSnapshot(const std::string& sessionId) {
  if (!ctxManager_ || sessionId.empty()) return;
  // Persist the PEAK, not the last request's count (2026-09-29, the
  // gauge-regression-on-restart bug): providers re-tokenize the same
  // history differently (80K vs 90K across the pool), so the LAST
  // request's count can be lower than the session peak — a restart
  // seeded that lower value and the gauge read as "fluctuating down".
  // The peak only ever falls at compaction, which resets it explicitly.
  ctxManager_->setMemory(sessionId, "usage.prompt_tokens",
                         std::to_string(usageTotals_.peakWindowTokens));
  ctxManager_->setMemory(sessionId, "usage.input_tokens",
                         std::to_string(usageTotals_.inputTokens));
  ctxManager_->setMemory(sessionId, "usage.output_tokens",
                         std::to_string(usageTotals_.outputTokens));
}

std::string LlamaClient::generate(const std::string& prompt) {
  // A fresh turn starts clean: cancelCurrent() only aborts the transfer that
  // was in flight when the user pressed Esc. If we don't reset here, the
  // latched flag makes every subsequent streamed request abort at the first
  // progress-callback tick (~5s in) with CURLE_ABORTED_BY_CALLBACK (42).
  resetCancel();

  CURL* curl = curl_easy_init();
  if (!curl) {
    return "Error: curl init failed";
  }

  // ---- Manual tool-call design ----------------------------------------------
  // Every turn ships the SAME request shape: a system prompt that embeds the
  // tool vocabulary, the conversation history, the user's prompt, AND the
  // strict response_format envelope {messages, tool_calls} (both required).
  // The model returns:
  //   - {messages: [], tool_calls: [{id,name,arguments}]}  -> wants to call tools
  //   - {messages: [{message}], tool_calls: []}            -> final reply
  // We loop on tool_calls until empty (bounded). The "tools"/"tool_choice"
  // OpenAI native fields are NEVER emitted by buildRequestBody anymore —
  // the `tools` arg to performWithRotation is null on every turn.
  // --------------------------------------------------------------------------
  const int MAX_TOOL_ITERATIONS = 64;  // bound so a chatty model can't loop forever

  if (!ctxManager_ || currentSessionId_.empty()) {
    curl_easy_cleanup(curl);
    return "Error: context manager not initialized or no session ID";
  }

  if (!toolManager_) {
    curl_easy_cleanup(curl);
    return "Error: ToolManager not initialized";
  }

  // Snapshot mutable config under the lock so concurrent admin setters can't
  // race with our reads. Lock is released immediately; never held across
  // curl_easy_perform. The inline setters take the same mutex, so a setter
  // either completes before we snapshot, or sees our release and writes
  // after — no torn reads.
  LlamaConfig cfg;
  std::string systemPromptSnapshot;
  Json::Value responseFormatSnapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cfg = config_;
    systemPromptSnapshot = systemPrompt_;
    responseFormatSnapshot = responseFormat_;
  }

  // ----- Tool gating --------------------------------------------------------
  // The local operator is implicitly admin, so every registered tool is
  // visible.
  const bool isAdminUser = true;

  // ----- Build the system prompt with embedded tool vocabulary --------------
  // The model learns the tool vocabulary here (NOT from an OpenAI `tools`
  // array — that's no longer shipped). We keep the prompt compact: small
  // models (GLM-5.2 family) get confused when the system prompt is bloated
  // with the full JSON-schema dump of every tool's parameters. So we render
  // a compact list: one line per tool — name, description, and parameter
  // names. Enough for the model to know what to call and what args to pass.
  Json::Value toolsJson = toolManager_->getToolsJson(isAdminUser);

  // The system prompt comes ONLY from config (no fallback, no persona).
  // The functional wire-contract instructions are appended below.
  std::string systemContent = systemPromptSnapshot;

  // Envelope rule — short and unambiguous. Both arrays MUST be present
  // (the strict schema rejects otherwise) but only one is populated per turn:
  // tool_calls=[] when answering, messages=[] when calling a tool.
  systemContent +=
      "\n\nThe JSON object MUST contain both \"messages\" and \"tool_calls\" arrays. "
      "To answer the user, put your reply text in messages[0].message and leave "
      "tool_calls empty: {\"messages\":[{\"message\":\"<reply>\"}],\"tool_calls\":[]}. "
      "To call a tool, leave messages empty and put the call in tool_calls: "
      "{\"messages\":[],\"tool_calls\":[{\"id\":\"call_1\",\"name\":\"<tool>\","
      "\"arguments\":\"{<json-args>}\"}]}. The arguments field is a JSON STRING "
      "containing the args object, not the object itself. Do not write any text "
      "outside the JSON object. "
      "messages[0].message is your reply TO THE USER; tool arguments are "
      "MACHINE PARAMETERS — never put your answer or conversation inside "
      "a tool call's arguments.";

  // Compact tool list — one line per tool. Skips the bloated parameter JSON
  // schema; just name + description + the parameter names. This is enough
  // for the model to know what to call and which args to pass without
  // drowning the system prompt in 20K of schema noise.
  if (toolsJson.isArray() && !toolsJson.empty()) {
    systemContent +=
        "\n\nTools (only call one when you genuinely need its data; otherwise just answer):\n";
    for (const auto& t : toolsJson) {
      const Json::Value& fn = t["function"];
      std::string name = fn.get("name", "").asString();
      std::string desc = fn.get("description", "").asString();
      // Param names — first-level keys of the parameters.properties object.
      std::string params;
      const Json::Value& props =
          fn.get("parameters", Json::Value()).get("properties", Json::Value());
      if (props.isObject()) {
        bool first = true;
        for (const std::string& p : props.getMemberNames()) {
          if (!first) params += ", ";
          params += p;
          first = false;
        }
      }
      std::string line = "- " + name;
      if (!desc.empty()) line += ": " + desc;
      if (!params.empty()) line += " (args: " + params + ")";
      systemContent += line + "\n";
    }
    systemContent +=
        "\nAfter a tool result comes back, you'll see it in the next user turn; "
        "then reply normally in messages[0].message.";
  }

  // ----- Build the message array (system + history + user) ------------------
  // The context window is the MODEL's context length in tokens
  // (cfg.maxContextTokens, resolved from the catalog — there is no
  // message-count knob anymore). History is fetched in one bounded SQLite
  // batch (kHistoryFetchRows); the TOKEN budget then decides what ships:
  // under budget everything goes verbatim; over budget, overflow older than
  // the keep-token tail (kCompactionKeepTokens) is LLM-summarized into ONE
  // user-role message prepended before it (Soul.pmod's [system + summary +
  // recent] shape). Any summarizer failure degrades to shipping verbatim —
  // compaction never fails a turn. maxContextTokens == 0 means the window
  // never resolved (unknown model, no explicit config): ship everything,
  // warn loudly at resolve time.
  const int fetchN = nexus::kHistoryFetchRows;
  auto history = ctxManager_->getHistory(currentSessionId_, fetchN);
  Json::Value messages(Json::arrayValue);
  Json::Value systemMsg;
  systemMsg["role"] = "system";
  systemMsg["content"] = systemContent;
  messages.append(systemMsg);

  // The newest history row id this request SHIPS — the anchor for the
  // provider's measured prompt count (2026-10-31). -1 = no history.
  long long anchorRowId = -1;
  if (cfg.maxContextTokens > 0) {
    // THE DURABLE CHECKPOINT (the memory-system fixes plan, Task 4):
    // the request-shape projection. The latest `compactions` row for the
    // session defines what ships — covered rows (id <= covers_id) are
    // excluded, ONE framed user message replaces them, and the shape
    // SURVIVES RESTART (the table is the source; the old in-memory
    // cache is superseded and dies in Task 6).
    std::vector<nexus::CompactionMsg> cmsgs;
    cmsgs.reserve(history.size());
    for (const auto& msg : history)
      cmsgs.push_back({msg.id, msg.role, msg.content});
    nexus::ContextManager::CompactionRow ckpt;
    bool haveCkpt = ctxManager_->latestCompaction(currentSessionId_, ckpt);
    std::vector<nexus::CompactionMsg> effective =
        haveCkpt ? nexus::trimCovered(cmsgs, ckpt.coversId) : cmsgs;
    // THE MEASURED BASELINE (2026-10-31): the provider's own count of the
    // last request's prompt + the rows appended since — the EXACT
    // occupancy, where the chars/4 estimate alone under-counts dense text
    // by ~28% (measured: ~165K estimated vs 192385 counted) and fired the
    // trigger too late — the next request then crossed the window and the
    // provider answered 400 (context_length).
    const long long occupancyFloor = measuredOccupancyFloor(effective);
    // THE SYNC PATH (generate() — the SUBAGENT CHILD's turn) keeps its own
    // inline compaction: once per turn (the async gate checks before every
    // request), the old compacted-fail fallback (it ships plan.recent
    // without a summary) and the uncalibrated gauge reset. The divergence
    // is deliberate for now (the audit's finding 2.6) — unifying the two
    // paths belongs to Phase 2, where the conversation comes from the
    // event log instead of the table.
    auto plan = nexus::planCompaction(
        effective, cfg.maxContextTokens, cfg.reservedContextTokens,
        nexus::compactionKeepTokens(cfg.maxContextTokens,
                                    cfg.reservedContextTokens),
        false, occupancyFloor);
    if (plan.needed) {
      // UI feedback: the summarizer call blocks the turn for several
      // seconds — the operator should SEE that this is compaction, not a
      // hung request.
      if (auto info = infoSinkSnapshot())
        info("compacting: context crossed the " +
             std::to_string(cfg.maxContextTokens / 1000) +
             "K token budget — summarizing " +
             std::to_string(plan.toSummarize.size()) + " older message(s)…");
      std::vector<Message> overflowMsgs;
      overflowMsgs.reserve(plan.toSummarize.size());
      for (const auto& cm : plan.toSummarize)
        overflowMsgs.push_back([&]() {
          Message m;
          m.id = cm.id;
          m.role = cm.role;
          m.content = cm.content;
          return m;
        }());
      // CONSOLIDATING UPDATE (Task 3): a previous checkpoint is embedded
      // so the model returns ONE consolidated summary, not a stack.
      const std::string prev = haveCkpt ? ckpt.summary : std::string();
      std::string summary =
          compactedHistorySummary(currentSessionId_, overflowMsgs, prev);
      long long before = nexus::checkpointTokensEstimate(prev);
      for (const auto& cm : plan.toSummarize)
        before += nexus::estimateTokens(cm.content);
      const long long after = nexus::checkpointTokensEstimate(summary);
      // THE SMALLER-THAN-SHADOW GUARD (Task 3 + final review finding 2):
      // the baseline is prev + the new rows (a consolidating update
      // shadows BOTH). A summary that would GROW the context is refused;
      // the previous shape still applies below.
      if (!summary.empty() &&
          nexus::summaryIsSmaller(summary, plan.toSummarize, prev)) {
        const long long newCovers = plan.toSummarize.back().id;
        // PERSIST GATES THE APPLY (final review finding 4): the ship
        // shape only advances when the row landed — a failed write must
        // not leave the in-memory shape ahead of the table (a silent
        // shape flip on the next request).
        if (ctxManager_->recordCompaction(currentSessionId_, summary,
                                           newCovers, before, after)) {
          resetWindowPeak();  // the gauge drops to the compacted shape
          ckpt.summary = summary;
          ckpt.coversId = newCovers;
          haveCkpt = true;
          effective = nexus::trimCovered(cmsgs, newCovers);
          Logger::log("[compaction] checkpoint recorded: covers_id=" +
                          std::to_string(newCovers) + " tokens " +
                          std::to_string(before) + "->" +
                          std::to_string(after) + "; shipping " +
                          std::to_string(effective.size()) + " verbatim",
                      Logger::INFO, "llama_client");
          // THE SUMMARY IS VISIBLE (the reference contract — claude-code
          // paints the summary as a transcript message; opencode persists
          // a compaction message row): the operator SEES what the context
          // became, not just the counts.
          if (auto info = infoSinkSnapshot()) {
            info("compacted " + std::to_string(plan.toSummarize.size()) +
                 " row(s) (~" + std::to_string(before) +
                 " tokens) — the context is now this summary:");
            info(summary);
          }
        } else {
          Logger::log("[compaction] checkpoint persist FAILED; shipping "
                      "previous shape",
                      Logger::WARN, "llama_client");
        }
      } else if (!summary.empty()) {
        Logger::log("[compaction] checkpoint REFUSED: summary not smaller "
                    "than the shadowed span; shipping previous shape",
                    Logger::WARN, "llama_client");
      } else if (auto info = infoSinkSnapshot()) {
        info("compaction skipped: summarizer returned nothing (keeping the "
             "most-recent window verbatim)");
      }
    }
    if (haveCkpt) {
      Json::Value sumMsg;
      sumMsg["role"] = "user";
      sumMsg["content"] = nexus::checkpointMessage(ckpt.summary);
      messages.append(sumMsg);
      for (const auto& cm : effective) {
        Json::Value jsonMsg;
        jsonMsg["role"] = cm.role;
        jsonMsg["content"] = cm.content;
        messages.append(jsonMsg);
        anchorRowId = cm.id;
      }
    } else if (plan.needed) {
      // COMPACTED-FAIL FALLBACK (final review finding 1): the trigger
      // fired but no checkpoint resulted (summarizer failed/refused/
      // unpersisted) — shipping the FULL history would exceed the
      // window and 400 the turn. Ship the in-budget sliding window
      // (plan.recent) exactly as the pre-plan behavior did; compaction
      // never fails the turn.
      for (const auto& cm : plan.recent) {
        Json::Value jsonMsg;
        jsonMsg["role"] = cm.role;
        jsonMsg["content"] = cm.content;
        messages.append(jsonMsg);
        anchorRowId = cm.id;
      }
    } else {
      for (const auto& msg : history) {
        Json::Value jsonMsg;
        jsonMsg["role"] = msg.role;
        jsonMsg["content"] = msg.content;
        messages.append(jsonMsg);
        anchorRowId = msg.id;
      }
    }
  } else {
    // Window unresolved (unknown model + no explicit config): NO trimming,
    // NO silent fallback guess — surface it so the operator fixes the knob.
    if (auto info = infoSinkSnapshot())
      info("context window unresolved for model '" + cfg.model +
           "' — set inference.max_context_tokens; history is unbounded");
    for (const auto& msg : history) {
      Json::Value jsonMsg;
      jsonMsg["role"] = msg.role;
      jsonMsg["content"] = msg.content;
      messages.append(jsonMsg);
      anchorRowId = msg.id;
    }
  }

  Json::Value userMsg;
  userMsg["role"] = "user";
  userMsg["content"] = prompt;
  messages.append(userMsg);

  // THE REQUEST'S SHAPE, OBSERVABLE ✓ (2026-11-18 ✓ — the operator's ask
  // ✓) — the SYNC path ✓ (the async path logs it at its request-build seam
  // ✓). The SUBAGENT'S CHILD rides this path ✓ — and the child's shape is
  // exactly what the operator wants to SEE ✓: the SEED ✓ (its marker ✓ +
  // its fact count ✓) and the ABSENCE of a copied history ✓ (the child's
  // context is the seed + the task ✓ — a copied history would show a large
  // message count ✓).
  Logger::log("[request-shape] session=" + currentSessionId_ + " " +
                  requestShapeSummary(messages) + " memory=none",
              Logger::DEBUG, "llama_client");

  // NOTE: the request body is no longer built here. performWithRotation asks
  // the rotator for the current Provider on each attempt and calls
  // buildRequestBody() with that provider — so top_k on/off, max_tokens_param,
  // response_format toggle and friends all get tailored to whichever endpoint
  // is currently selected. Do NOT pin CURLOPT_URL here either; the per-attempt
  // lambda inside performWithRotation sets CURLOPT_URL to provider.apiUrl.
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);  // explicit: curl default

  std::string content;

  // Estimate tokens for rate limiting. THE CAP IS NOT A BILL ✓ (2026-11-19
  // ✓ — the live defect ✓): the estimate charges the input + a bounded
  // output allowance ✓ (nexus::estimateRequestTokens ✓) — the old estimate
  // charged the whole max_tokens cap ✓, so the operator's config (262144 ✓)
  // refused EVERY sync call ✓ (the subagent's child engine was dead ✓).
  int estimatedTokens = nexus::estimateRequestTokens(prompt, cfg.maxTokens);

  if (rateLimiter_) {
    auto rateLimitStatus = rateLimiter_->checkRateLimit(estimatedTokens);
    if (!rateLimitStatus.allowed) {
      Logger::log("Rate limit hit: " + rateLimitStatus.message + ", waiting " +
                      std::to_string(rateLimitStatus.retryAfter.count()) + "s",
                  Logger::WARN, "llama_client");
      std::this_thread::sleep_for(rateLimitStatus.retryAfter);
      rateLimitStatus = rateLimiter_->checkRateLimit(estimatedTokens);
      if (!rateLimitStatus.allowed) {
        curl_easy_cleanup(curl);
        return "Error: Rate limit exceeded. Please wait before making more requests. "
               "Retry after " +
               std::to_string(rateLimitStatus.retryAfter.count()) + " seconds.";
      }
    } else if (rateLimitStatus.warning) {
      Logger::log("Rate limit warning: " + std::to_string(static_cast<int>(rateLimitStatus.utilization * 100)) +
                      "% utilization",
                  Logger::WARN, "llama_client");
    }
  }

  // ----- Manual tool-call loop ---------------------------------------------
  // We send the request, parse the strict envelope from `choices[0].message.
  // content` (a JSON string), and:
  //   - if tool_calls is non-empty: execute each tool, append an assistant
  //     echo (the raw envelope JSON string) plus a user message with all
  //     tool results, then loop.
  //   - if tool_calls is empty: extract messages[0].message (the final
  //     reply) and we're done.
  // The loop is bounded by MAX_TOOL_ITERATIONS so a chatty model can't run
  // forever. All turns ship null tools + sendToolChoice=false (those params
  // are ignored by buildRequestBody under the manual design, but null/false
  // matches the new contract —response_format always ships).
  Json::CharReaderBuilder readerBuilder;
  Json::StreamWriterBuilder writerBuilder;
  writerBuilder["indentation"] = "";

  // Wrap a plain-text error message in the strict envelope so downstream
  // consumers can always parse a valid envelope and the user sees
  // the actual transport/runtime error (not the generic "(no valid response)"
  // schema-violation string, which would be misleading here). The contract:
  // every value returned from generate() is either the real envelope or one
  // of these error envelopes — never raw prose.
  auto makeErrorEnvelope = [&](const std::string& msg) -> std::string {
    Json::Value synth;
    synth["messages"] = Json::Value(Json::arrayValue);
    Json::Value m;
    m["message"] = msg;
    synth["messages"].append(m);
    synth["tool_calls"] = Json::Value(Json::arrayValue);
    return Json::writeString(writerBuilder, synth);
  };

  int iteration = 0;
  while (iteration < MAX_TOOL_ITERATIONS) {
    iteration++;

    // Steer injection point (kimi-code pattern): at each step boundary —
    // after the previous tool batch's results are already in `messages`,
    // before the next request is built — fold any steered operator text in
    // as user-role messages, and persist them so the history a later
    // getHistory() returns reflects exactly what the model saw. A steer
    // arriving while a request is in flight waits one boundary; one
    // arriving after the final answer stays queued for the NEXT turn's
    // first boundary.
    {
      std::deque<SteerEntry> batch;
      {
        std::lock_guard<std::mutex> lk(steerMutex_);
        if (!steerQueue_.empty()) batch.swap(steerQueue_);
      }
      for (const auto& s : batch) {
        Json::Value steerMsg;
        steerMsg["role"] = "user";
        steerMsg["content"] = s.text;
        messages.append(steerMsg);
        Message m;
        m.role = "user";
        m.content = s.text;
        m.timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
        ctxManager_->addMessage(currentSessionId_, m);
        Logger::log("steer injected: " + s.text, Logger::INFO, "llama_client");
        emitSteerEcho(s);
      }
    }

    // Native tools are gated per-provider (Provider::sendNativeTools) inside
    // buildRequestBody; for manual-envelope providers this array is ignored.
    // tool_choice=auto on every tool-turn; nudges pass false ("none").
    // Streaming is an operator config choice (LlamaConfig::stream, read off
    // the locked snapshot above), further AND-gated per attempt by the
    // provider's sendStream capability knob.
    auto result = performWithRotation(curl, messages,
                                      toolManager_ ? toolManager_->getToolsJson(true)
                                                   : Json::Value(Json::arrayValue),
                                      responseFormatSnapshot,
                                      /*sendToolChoice=*/true,
                                      /*stream=*/cfg.stream);
    std::string response_data = std::move(result.body);
    long response_code = result.httpCode;

    if (response_code == 0) {
      content = makeErrorEnvelope("CURL error: request failed (no response from server)");
      break;
    }
    if (response_code != 200) {
      // Include a response-body snippet in the log — the bare status hides
      // the actual reason (provider JSON error objects pinpoint bad model
      // names, oversized params, etc.). Mirrors the async path's
      // [async-http] hard-bail diagnostic (httpDiagnosticSuffix).
      std::string bodySnip = response_data.empty() ? "(empty)" : response_data;
      if (bodySnip.size() > 300) bodySnip = bodySnip.substr(0, 300) + "...";
      Logger::log("[generate] HTTP " + std::to_string(response_code) +
                      " body[0..300]=" + bodySnip,
                  Logger::ERROR, "llama_client");
      // 400-with-context-overflow: TODO route through the async engine's
      // salvage hook when sync is retired; for now the sync path surfaces
      // the envelope error (the interactive path is async already).
      content = makeErrorEnvelope("HTTP error: " + std::to_string(response_code));
      break;
    }

    // Parse the chat-completion envelope (OBJECT contract — see
    // parseJsonObject).
    Json::Value root;
    if (!parseJsonObject(response_data, root)) {
      content = makeErrorEnvelope("JSON parse error");
      break;
    }

    // Record token usage from this response (rate limiter + status bar).
    // The anchor + session + model record the MEASURED baseline for the
    // next turn's compaction floor (2026-10-31).
    noteUsage_(root, anchorRowId, currentSessionId_, cfg.model);

    if (!root.isMember("choices") || root["choices"].empty()) {
      content = makeErrorEnvelope("Error: empty choices in response");
      break;
    }
    Json::Value message = root["choices"][0]["message"];

    // Reasoning arrives inline on the message for the NON-streaming path
    // (the 429 / stream-rejected fallback never streams deltas, so we surface
    // whatever came back here). Ship it once to the UI via the reasoning
    // stream sink — the UI unifies this with live-delta reasoning (they're
    // the same pipe and format; you'll just see it appear "overwall at once").
    {
      StreamSink sink = streamSinkSnapshot();
      if (message.isMember("reasoning_content") &&
          message["reasoning_content"].isString()) {
        const std::string rc = message["reasoning_content"].asString();
        if (!rc.empty() && sink.onReasoning) sink.onReasoning(rc);
      }
    }

    // The model returns content as a JSON string matching the strict
    // envelope. If `content` is missing, fall back to native message.tool_calls
    // (some providers route there despite the strict schema) — but that's a
    // degenerate case; probe_3 confirmed NIM emits inside `content`.
    std::string contentStr = message.get("content", "").asString();

    // DIAGNOSTIC: log the raw model output BEFORE any parsing so we can
    // distinguish "model emitted a valid envelope" from "model emitted raw
    // prose / markdown-fenced JSON / partial-envelope." Without this line the
    // only post-hoc evidence of a schema violation is the synth-fallback WARN
    // at the bottom of this branch, which fires only AFTER the nudge loop and
    // logs only the post-nudge (possibly still-bad) content. This DEBUG entry
    // captures iteration #, byte length, branch hint (envelope looks valid?
    // native tool_calls present?), and a 300-char snippet. We DO NOT collapse
    // newlines here — the raw shape (single-line JSON vs multi-line prose) is
    // itself diagnostic. Truncated to 300 to bound log noise on large tool
    // echoes; the full content is recoverable from the assistant-row db write
    // at extractReadableAssistantText time if a deeper look is needed.
    {
      std::string raw_snip = contentStr;
      if (raw_snip.size() > 300) raw_snip = raw_snip.substr(0, 300) + "...";
      bool starts_brace = !contentStr.empty() && contentStr.front() == '{';
      bool has_native_tc = message.isMember("tool_calls") &&
                           message["tool_calls"].isArray() &&
                           !message["tool_calls"].empty();
      Logger::log("[llm-raw] iter=" + std::to_string(iteration) +
                      " len=" + std::to_string(contentStr.size()) +
                      " starts_brace=" + (starts_brace ? "1" : "0") +
                      " native_tool_calls=" + (has_native_tc ? "1" : "0") +
                      " snip=\"" + raw_snip + "\"",
                  Logger::DEBUG, "llama_client");
    }

    // Try to parse contentStr as the strict envelope. parseJsonObject
    // enforces the OBJECT contract — a digit-leading reply parses as the
    // integer it literally is, never as an envelope (jsoncpp's lenient
    // default silently accepted "21 of 22 passed..." as 21 and the
    // member access below then threw; live 2026-10-17).
    //
    // NATIVE-MODE EXCLUSION (operator ruling 2026-10-20): when the request
    // shipped native tools, the manual envelope does NOT exist on this
    // transport — parsing or salvaging envelope-shaped content teaches
    // the model the leak "works". Envelope-shaped content in native mode
    // goes to the NUDGE, never to the salvage.
    Json::Value envelope;
    bool envelopeParsed = false;
    if (!result.nativeToolsShipped) {
      envelopeParsed = parseJsonObject(contentStr, envelope);
      if (!envelopeParsed && !contentStr.empty()) {
      // Salvage pass: some models emit tool-call arguments as a JSON string
      // with UNESCAPED inner quotes ("arguments":"{"timezone": "US"}") which
      // makes the whole envelope unparseable and would burn the nudge loop on
      // an unfixable shape (observed live on stealth/ox-alpha, 2026-08-22).
      // repairUnescapedArguments rewrites them to inline objects; the tool
      // branch + parseToolCallEntry accept those. Only runs on a failed parse,
      // so well-formed output is never touched.
      std::string repaired;
      if (nexus::repairUnescapedArguments(contentStr, repaired)) {
        Logger::log("[llm-repair] unescaped tool-call arguments string salvaged" +
                        std::string(" snip=\"") +
                        (repaired.size() > 200 ? repaired.substr(0, 200) + "...\""
                                               : repaired + "\""),
                    Logger::WARN, "llama_client");
        contentStr = repaired;
        envelopeParsed = parseJsonObject(contentStr, envelope);
      }
      }
    }

    // Identify which path we extracted tool_calls from. An EMPTY tool_calls
    // array is a final reply (the model chose not to call any tool), so both
    // branches require a NON-EMPTY array to enter the tool-execution path.
    // Without the !empty() check here, "tool_calls":[] would be treated as
    // "wants to call tools" and the loop would spin until MAX_TOOL_ITERATIONS.
    Json::Value toolCallsArray; // will be filled if the loop should continue
    // Native-batch bookkeeping: when the provider routed tool calls as
    // native message.tool_calls (OpenAI shape), the echo/results below use
    // the native message forms (assistant.tool_calls + one role:"tool"
    // message per call) so providers that mandate that shape are seamless.
    bool nativeToolBatch = false;
    Json::Value nativeToolCallsRaw;   // exact native tool_calls array
    std::string nativeTurnText;       // textual content alongside the calls

    if (envelopeParsed && envelope.isMember("tool_calls") && envelope["tool_calls"].isArray() &&
        !envelope["tool_calls"].empty()) {
      toolCallsArray = envelope["tool_calls"];
      Logger::log("[llm-branch] iter=" + std::to_string(iteration) +
                      " tool-turn/envelope N=" +
                      std::to_string(toolCallsArray.size()),
                  Logger::DEBUG, "llama_client");
    } else if (message.isMember("tool_calls") && message["tool_calls"].isArray() &&
               !message["tool_calls"].empty()) {
      // Degenerate/native: provider routed to native tool_calls. Adapt by
      // re-shaping into our envelope entry form for execution, and keep the
      // raw native array for a native-shaped echo below.
      Logger::log("[llm-branch] iter=" + std::to_string(iteration) +
                      " tool-turn/native-tc N=" +
                      std::to_string(message["tool_calls"].size()) +
                      " (provider routed tool_calls outside content) ",
                  Logger::DEBUG, "llama_client");
      nativeToolBatch = true;
      nativeToolCallsRaw = message["tool_calls"];
      nativeTurnText = contentStr;
      toolCallsArray = Json::Value(Json::arrayValue);
      for (const auto& tc : message["tool_calls"]) {
        Json::Value e;
        e["id"] = tc.get("id", "");
        e["name"] = tc.get("function", Json::Value()).get("name", "");
        e["arguments"] = tc.get("function", Json::Value()).get("arguments", "");
        toolCallsArray.append(e);
      }
      // Build a synthetic envelope string for the assistant echo (so the
      // history looks like the model emitted the envelope even if it didn't).
      Json::Value synth;
      synth["messages"] = Json::Value(Json::arrayValue);
      synth["tool_calls"] = toolCallsArray;
      contentStr = Json::writeString(writerBuilder, synth);
    } else {
      // DIAGNOSTIC: which sub-branch the final-reply path entered. If the
      // envelope parsed AND `messages` is non-empty, the model honored the
      // schema — clean path, no nudge needed. If `envelopeParsed` is false the
      // model emitted prose/partial-JSON (this is the case we're investigating
      // for z-ai/glm-5.2). The per-nudge logs below will track recovery.
      Logger::log("[llm-branch] iter=" + std::to_string(iteration) +
                      " final-turn envelope_parsed=" +
                      (envelopeParsed ? "1" : "0") +
                      " has_messages=" +
                      (envelopeParsed && envelope.isMember("messages") &&
                       envelope["messages"].isArray()
                           ? (envelope["messages"].empty() ? "empty"
                                                           : "nonempty")
                           : "absent") +
                      " has_tool_calls=" +
                      (envelopeParsed && envelope.isMember("tool_calls") &&
                       envelope["tool_calls"].isArray()
                           ? (envelope["tool_calls"].empty() ? "empty"
                                                              : "nonempty")
                           : "absent"),
                  Logger::DEBUG, "llama_client");
      // No tool calls — final reply (or empty/error). The contract with
      // the model is the strict envelope
      //   {"messages":[{"message":"..."}, ...], "tool_calls":[]}
      // (see schemas/default.json, shipped as response_format on every turn).
      // We will NOT forward raw prose. A model that ignores
      // response_format and emits prose gets nudged up to maxRetries times;
      // if it still won't comply, we synthesize a minimal envelope wrapping
      // whatever it said and log the schema violation at WARN. The caller
      // trusts that what reaches it parses as the envelope.
      content = contentStr;

      // NATIVE mode (industry-standard tool calling): the serving attempt
      // shipped native tools and suppressed the envelope response_format —
      // prose IS the final reply (any tool calls arrived as server-
      // structured message.tool_calls and were handled above). Wrap it into
      // the internal envelope shape so the downstream contract (agent reply
      // extraction, history, UI settle) is unchanged, and skip the
      // manual-mode validation/nudge machinery entirely.
      // THE GUARD: envelope-shaped content is a tool-call RETRY-INTENT
      // (the model's manual-envelope habit leaking as prose), never an
       // answer — it falls through to the manual machinery instead.
      /// THE STRUCTURAL GATE (2026-10-24, "no hacks" ruling): on the
      /// native transport the reply channel is PROSE — a final reply
      /// NEVER OPENS WITH '{' (opensWithBrace). Any brace-rooted
      /// content is a tool-call emission in some dialect, complete or
      /// truncated; the live shapes were the collapsed entry
      /// {"bin":...,"id":...,"type":"shell"} (2026-10-22 16:18:11) and
      /// the bare arguments {"bin":...,"args":...,"background":true}
      /// (2026-10-24) — both painted raw JSON as the answer when the
      /// guards of the day only knew their own dialect. Nudged instead,
      /// the model re-emits through the native mechanism and the
      /// formatted rows paint.
      const bool nativeFinal = result.nativeToolsShipped &&
                               !contentStr.empty() &&
                               !opensWithBrace(contentStr);
      if (nativeFinal) {
        content = proseAsEnvelope(contentStr);
        Logger::log("[llm-branch] native final reply (prose, len=" +
                        std::to_string(contentStr.size()) + ")",
                    Logger::DEBUG, "llama_client");
      }

      // Save the ORIGINAL model output (before any nudge) for the synth
      // fallback's WARN log. The prose-vs-envelope distinction for the
      // FIRST turn is what tells us whether the model ignored response_format
      // on the initial attempt — distinct from "the model kept emitting prose
      // even after 2 nudges," which is what the post-loop `content` reflects
      // at line 1251. Capturing this here means the WARN site can correlate
      // the leak symptom to the wire-level original output.
      std::string firstTurnRaw = contentStr;

      // Validate the model's response against the response_format schema using
      // valijson when available, falling back to structural check otherwise.
      // The responseFormatSnapshot was captured at the start of generate().
      auto isValidEnvelope = [&](const std::string& s) -> bool {
        return validateResponseAgainstSchema(s, responseFormatSnapshot);
      };

      // Schema-violation nudge: trigger when content is empty OR isn't a valid
      // envelope. Previously the trigger was only `content.empty()`, which let
      // raw prose slip through to the user (the leak we're fixing). The nudge
      // message is tailored to which failure mode we saw so the model gets a
      // specific correction rather than a generic "please respond".
      int retryCount = 0;
      const int maxRetries = 8;  // native-mode leaks need more correction rounds (operator 2026-10-24: budget 8)
      // THE RECOVERY FLAG (2026-11-15): the nudge loop below may receive a
      // REAL native tool call — the model doing exactly what the nudge
      // asked. That call must be EXECUTED, not discarded, and the turn must
      // NOT close on it.
      bool recoveredViaToolCalls = false;
      // NATIVE-MODE: isValidEnvelope validates against the MANUAL envelope
      // schema — a leaked envelope IS a valid envelope, so it would pass and
      // exit the loop as "valid" with the tool calls lost. In native mode
      // the ONLY valid exit is nativeFinal (clean prose); envelope-shaped
      // content keeps the loop running (nudge) until recovery or budget.
      while (!nativeFinal &&
             (result.nativeToolsShipped || !isValidEnvelope(content)) &&
             retryCount < maxRetries) {
        // DIAGNOSTIC: log the trigger for this nudge attempt — which failure
        // mode we're recovering from (empty vs prose) and a 300-char snippet
        // of the offending content (newlines preserved; the shape itself is
        // diagnostic). The follow-up log after the nudge HTTP completes lets
        // us trace whether nudges are converting the model toward compliance
        // or returning the same prose over and over.
        {
          std::string trig_snip = content;
          if (trig_snip.size() > 300) trig_snip = trig_snip.substr(0, 300) + "...";
          // Classify the trigger: "empty" (blank content), "empty_msg" (envelope
          // present but every messages[].message is empty), or "invalid" (raw
          // prose / no envelope at all).
          std::string trigger;
          if (content.empty()) {
            trigger = "empty";
          } else {
            Json::Value tv;
            std::istringstream tvs(content);
            std::string tverr;
            if (Json::parseFromStream(readerBuilder, tvs, &tv, &tverr) &&
                tv.isObject() && tv.isMember("messages") &&
                tv["messages"].isArray() && !tv["messages"].empty() &&
                tv.isMember("tool_calls") && tv["tool_calls"].isArray()) {
              trigger = "empty_msg";
            } else {
              trigger = "invalid";
            }
          }
          Logger::log("[llm-nudge] try=" + std::to_string(retryCount + 1) +
                          "/" + std::to_string(maxRetries) +
                          " trigger=" + trigger +
                          " prev_snip=\"" + trig_snip + "\"",
                      Logger::DEBUG, "llama_client");
        }
        // Tailor the nudge to the failure mode so the model gets a specific
        // correction, not a generic "please respond".
        std::string nudgeMsg;
        if (content.empty()) {
          nudgeMsg = "Your previous response was empty. Please provide a response.";
        } else {
          // Distinguish "envelope shape OK but messages are all blank" (the
          // empty_msg trigger) from raw prose (the invalid trigger). Both get
          // pointed at the strict-shape requirement; the empty_msg form tells
          // the model its envelope parsed but produced no usable text, which
          // is the case that, uncorrected, reached the user as a blank reply.
          bool emptyMsgTrigger = [&]{
            Json::Value tv;
            std::istringstream tvs(content);
            std::string tverr;
            if (!Json::parseFromStream(readerBuilder, tvs, &tv, &tverr)) return false;
            if (!tv.isObject() || !tv.isMember("messages") ||
                !tv["messages"].isArray() || tv["messages"].empty() ||
                !tv.isMember("tool_calls") || !tv["tool_calls"].isArray()) {
              return false;
            }
            for (const auto& m : tv["messages"]) {
              if (!m.get("message", "").asString().empty()) return false;
            }
            return true;
          }();
          if (emptyMsgTrigger && !result.nativeToolsShipped) {
            // NATIVE-MODE EXCLUSION (live 2026-10-22 13:38: the model's
            // .content-dialect envelope classified empty_msg in a NATIVE
            // session and this branch taught the manual envelope shape —
            // re-seeding the exact habit the nudge exists to correct; the
            // model then narrated "the platform salvaged my calls"). The
            // envelope does not exist on the native transport: empty_msg
            // there is just another tool-call retry-intent — the native
            // nudge below teaches the native mechanism instead.
            nudgeMsg = "Your previous envelope parsed but every messages[].message "
                       "was an empty string. Reply ONLY with the strict JSON object "
                       "{\"messages\":[{\"message\":\"<your non-empty text>\"}],"
                       "\"tool_calls\":[]} where <your non-empty text> is the actual "
                       "answer to the user. Both arrays must be present; tool_calls is "
                       "empty when you are answering the user.";
          } else if (result.nativeToolsShipped) {
            // NATIVE transport: never teach the envelope here — the shape
            // doesn't exist on this path; re-teaching it seeds the very
            // confusion the nudge is correcting.
            nudgeMsg = nativeToolsNudge();
          } else {
            nudgeMsg = "Your previous response was not valid JSON matching the required "
                       "envelope. Reply ONLY with the strict JSON object "
                       "{\"messages\":[{\"message\":\"<your text>\"}],\"tool_calls\":[]} "
                       "and NOTHING else — no markdown fences, no commentary, no "
                       "preamble. Both arrays must be present; tool_calls is empty when "
                       "you are answering the user.";
          }
        }

        messages.append(Json::Value());
        messages[messages.size() - 1]["role"] = "assistant";
        messages[messages.size() - 1]["content"] = content; // echo the bad turn
        messages.append(Json::Value());
        messages[messages.size() - 1]["role"] = "user";
        messages[messages.size() - 1]["content"] = nudgeMsg;

        // THE NUDGE MUST STILL SHIP THE TOOLS (2026-11-15): the nudge
        // asks the model to use the tool-calling mechanism — a request
        // WITHOUT the tool schema gives it no mechanism to use, so the
        // recovery was impossible by construction (the model could only
        // repeat the prose the nudge was correcting). tool_choice stays
        // false ("none"): the nudge ASKS, it does not force.
        auto nudgeResult = performWithRotation(
            curl, messages,
            toolManager_ ? toolManager_->getToolsJson(true)
                         : Json::Value(Json::arrayValue),
            responseFormatSnapshot,
            /*sendToolChoice=*/false);
        long nudgeCode = nudgeResult.httpCode;
        std::string nudgeResp = std::move(nudgeResult.body);
        if (nudgeCode != 200) {
          retryCount++;
          continue;
        }
        Json::Value nudgeRoot;
        if (!parseJsonObject(nudgeResp, nudgeRoot)) {
          retryCount++;
          continue;
        }
        noteUsage_(nudgeRoot);
        // THE RECOVERY (2026-11-15): the model answered the nudge with a
        // REAL native tool call — the nudge's job is done and the call must
        // be EXECUTED. Reading only `content` (as this loop did) threw the
        // call away, kept nudging, and killed the child with "turn aborted
        // after the nudge budget" WHILE THE MODEL WAS BEHAVING EXACTLY AS
        // ASKED. The native batch is handed to the tool-execution code
        // below in the same shape as a normal native tool turn.
        {
          const Json::Value& nudgeMsgObj = nudgeRoot["choices"][0]["message"];
          if (nudgeMsgObj.isMember("tool_calls") &&
              nudgeMsgObj["tool_calls"].isArray() &&
              !nudgeMsgObj["tool_calls"].empty()) {
            nativeToolBatch = true;
            nativeToolCallsRaw = nudgeMsgObj["tool_calls"];
            nativeTurnText = nudgeMsgObj.get("content", "").asString();
            toolCallsArray = Json::Value(Json::arrayValue);
            for (const auto& tc : nudgeMsgObj["tool_calls"]) {
              Json::Value e;
              e["id"] = tc.get("id", "");
              e["name"] = tc.get("function", Json::Value()).get("name", "");
              e["arguments"] = tc.get("function", Json::Value()).get("arguments", "");
              toolCallsArray.append(e);
            }
            Json::Value synth;
            synth["messages"] = Json::Value(Json::arrayValue);
            synth["tool_calls"] = toolCallsArray;
            content = Json::writeString(writerBuilder, synth);
            recoveredViaToolCalls = true;
            Logger::log("[llm-nudge] recovered via native tool_calls (N=" +
                            std::to_string(toolCallsArray.size()) +
                            ") — executing the call",
                        Logger::INFO, "llama_client");
            break;
          }
        }
        content = nudgeRoot["choices"][0]["message"].get("content", "").asString();
        retryCount++;
        // DIAGNOSTIC: post-nudge content snapshot. The retryCount was already
        // incremented, so the index reported here is the attempt we just
        // consumed (retryCount indexes the attempt that already happened).
        {
          std::string post_snip = content;
          if (post_snip.size() > 300) post_snip = post_snip.substr(0, 300) + "...";
          bool post_brace = !content.empty() && content.front() == '{';
          Logger::log("[llm-nudge] done=" + std::to_string(retryCount) +
                          "/" + std::to_string(maxRetries) +
                          " now_valid=" + (isValidEnvelope(content) ? "1" : "0") +
                          " starts_brace=" + (post_brace ? "1" : "0") +
                          " snip=\"" + post_snip + "\"",
                      Logger::DEBUG, "llama_client");
        }
      }

      // Last-resort synthesis: if the model still hasn't complied, wrap the
      // raw text in a minimal envelope so the envelope contract
      // is honored. Log at WARN with enough context to find the offender
      // (provider URL, model, snippet of the offending output).
      // A RECOVERED native tool call is never synthesised over — the call
      // is real work the model asked for.
      if (!recoveredViaToolCalls && !isValidEnvelope(content)) {
        std::string rawForEnvelope = content;
        std::string snippet = content;
        if (snippet.size() > 200) snippet = snippet.substr(0, 200) + "...";
        // Collapse newlines/tabs in the snippet for log readability.
        for (char& ch : snippet) {
          if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        }
        // firstTurnRaw is what the model emitted on the VERY first final-reply
        // attempt — i.e. before any nudge mutate the conversation. Correlating
        // this with the post-nudge `content` is how we tell "model honored
        // response_format originally, nudge re-broke it" from "model has NEVER
        // honored response_format on this endpoint." Truncate-collapsed like
        // the snippet above, but kept separate so they're distinguishable in
        // the log line.
        std::string first_snip = firstTurnRaw;
        if (first_snip.size() > 200) first_snip = first_snip.substr(0, 200) + "...";
        for (char& ch : first_snip) {
          if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        }
        Logger::log("Schema violation: response_format not honored. model=" +
                        cfg.model + " apiUrl=" + cfg.apiUrl +
                        " first_turn_snippet=\"" + first_snip + "\"" +
                        " post_nudge_snippet=\"" + snippet + "\"" +
                        " nudge_retries=" + std::to_string(maxRetries),
                    Logger::WARN, "llama_client");
        // Build the synthetic envelope: {"messages":[{"message":<raw>}],
        // "tool_calls":[]}. Empty content (or envelope-with-empty-messages,
        // the post-nudge case the new isValidEnvelope now also rejects) →
        // "(no response)" so the caller emits something coherent instead
        // of the raw envelope JSON itself.
        if (rawForEnvelope.empty()) rawForEnvelope = "(no response)";
        else {
          // If content parses as the strict envelope, walk messages[] and
          // build the synthetic wrap from only non-empty entries. Two
          // outcomes:
          //   - Every entry empty (the post-nudge empty_msg case): substitute
          //     "(no response)" so the user gets a coherent line.
          //   - Mix of non-empty + empty (model kept the trailing empty slot
          //     after 2 nudges): keep only non-empty entries, drop the empty
          //     one. Without this drop, the synth wrap would stringify the
          //     WHOLE messages[] array into a single `<message>` string,
          //     shipping raw `[{"message":"hi"},{"message":""}]` to the
          //     transcript — a separate empty-leak surface (raw-JSON-spam).
          Json::Value ev;
          std::istringstream evs(rawForEnvelope);
          std::string everr;
          if (Json::parseFromStream(readerBuilder, evs, &ev, &everr) &&
              ev.isObject() && ev.isMember("messages") &&
              ev["messages"].isArray() && !ev["messages"].empty() &&
              ev.isMember("tool_calls") && ev["tool_calls"].isArray()) {
            std::string joined;
            bool first = true;
            for (const auto& m : ev["messages"]) {
              std::string piece = m.get("message", "").asString();
              if (piece.find_first_not_of(" \t\r\n") == std::string::npos) continue;
              if (!first) joined += "\n";
              joined += piece;
              first = false;
            }
            rawForEnvelope = joined.empty() ? "(no response)" : joined;
          }
        }
        Json::Value synth;
        synth["messages"] = Json::Value(Json::arrayValue);
        Json::Value m;
        m["message"] = rawForEnvelope;
        synth["messages"].append(m);
        synth["tool_calls"] = Json::Value(Json::arrayValue);
        content = Json::writeString(writerBuilder, synth);
      }
      // Steer-before-break: a Ctrl+S that arrived while THIS last request
      // was in flight can never be consumed by a later step boundary — the
      // queue must never strand operator input after the turn "ends".
      // kimi-code semantics: a live steer keeps the turn open; the reply we
      // just got is echoed into messages[] followed by the steered user
      // text, and we take another loop iteration instead of returning.
      if (!recoveredViaToolCalls) {
        std::deque<SteerEntry> pending;
        {
          std::lock_guard<std::mutex> lk(steerMutex_);
          if (!steerQueue_.empty()) pending.swap(steerQueue_);
        }
        if (!pending.empty()) {
          Json::Value assistantEcho;
          assistantEcho["role"] = "assistant";
          assistantEcho["content"] = content;  // the reply we're mid-folding
          messages.append(assistantEcho);
          for (const auto& s : pending) {
            Json::Value steerMsg;
            steerMsg["role"] = "user";
            steerMsg["content"] = s.text;
            messages.append(steerMsg);
            Message m;
            m.role = "user";
            m.content = s.text;
            m.timestamp =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            ctxManager_->addMessage(currentSessionId_, m);
            Logger::log("steer injected at turn-close: " + s.text,
                        Logger::INFO, "llama_client");
            emitSteerEcho(s);
          }
          continue;  // the model now answers the steer; turn stays open
        }
        break; // exit the tool-call loop; we have an envelope compliant final reply
      }
      // RECOVERY: the nudge produced a real native tool call — fall through
      // to the tool-execution code below and run it.
    }

    // ----- Execute each tool call ------------------------------------------
    // Per-call (id, name, result) captured for the echo below; in
    // envelope mode results are folded into one user-role text message, in
    // native mode they become one `role:"tool"` message per call.
    Json::Value resultsMsg;
    resultsMsg["role"] = "user";
    std::string resultsBody;
    std::vector<std::string> perCallIds;
    std::vector<std::string> perCallResults;
    auto toolSink = toolEventSinkSnapshot();

    for (Json::ArrayIndex i = 0; i < toolCallsArray.size(); ++i) {
      const Json::Value& tc = toolCallsArray[i];
      // Structural gate: reject malformed entries with a reason fed back to
      // the model, instead of throwing inside .asString() or executing a
      // tool with unparseable args (see tool_call_parse.h).
      nexus::ParsedToolCall call;
      std::string callErr;
      std::string tool_name;
      std::string tool_id;
      std::string tool_result;
      if (!nexus::parseToolCallEntry(tc, call, callErr)) {
        Logger::log("Malformed tool_call[" + std::to_string(i) +
                        "] rejected: " + callErr,
                    Logger::WARN, "llama");
        tool_name = "(unparsed)";
        tool_result = "Error: malformed tool call rejected: " + callErr +
                      ". Re-emit the tool_calls entry as "
                      "{\"id\":\"call_1\",\"name\":\"<tool>\","
                      "\"arguments\":\"{...}\"}";
      } else {
        tool_name = call.name;
        tool_id = call.id;

        if (toolSink) {
          // Full args JSON (bounded): the UI formats its own per-tool
          // marquee (shell → "cmd string", read_file → path, ...). Write_file
          // content blocks can be big, so cap at 64KiB — the UI's previewer
          // falls back to a raw capped dump when the JSON won't parse.
          Json::StreamWriterBuilder wb;
          wb["indentation"] = "";
          std::string preview = call.args.isNull() ? std::string()
                                                  : Json::writeString(wb, call.args);
          if (preview.size() > 65536) preview = preview.substr(0, 65536);
          toolSink({/*start=*/true, tool_name, preview, "", 0, 0, false});
        }

        // Callable check spans BOTH tool paths: manifest plugins
        // (getTool) and Stage-2 MCP virtuals (isToolLoaded ORs loaded_ +
        // virtuals_) — executeTool dispatches either.
        const bool toolCallable = toolManager_->getTool(tool_name) != nullptr ||
                                  toolManager_->isToolLoaded(tool_name);
        if (!toolCallable) {
          tool_result = "Error: Unknown tool: " + tool_name;
        } else if (false) {  // adminOnly gating (unused port): local operator is admin
          tool_result = "Error: tool unavailable";
        } else {
          tool_result = toolManager_->executeTool(tool_name, call.args);
        }
        if (toolSink) {
          // Raw result, truncated at 8KiB (the UI does its own per-tool
          // 3-line fold); resultMoreLines covers the drop so the UI's
          // "… +N more lines" hint is accurate. isError: "Error"-prefixed
          // results AND shell-style exit_code!=0 payloads.
          constexpr std::size_t kPreviewCap = 8192;
          // JSON-valid bounding (see boundedResultPreview): the UI
          // re-parses the envelope — a mid-JSON byte cap degrades the
          // result row to a raw dump.
          std::string prev = boundedResultPreview(tool_result, kPreviewCap);
          int droppedLines = 0;
          if (tool_result.size() > prev.size()) {
            for (std::size_t ci = prev.size(); ci < tool_result.size(); ++ci)
              if (tool_result[ci] == '\n') ++droppedLines;
          }
          bool isErr = tool_result.rfind("Error:", 0) == 0 ||
                       tool_result.rfind("Error", 0) == 0;
          toolSink({/*start=*/false, tool_name, "", prev,
                    tool_result.size(), droppedLines, isErr,
                    backgroundJobIdOf(tool_result)});
        }
      }

      if (i > 0) resultsBody += "\n";
      resultsBody += "Tool result for " + tool_name;
      if (!tool_id.empty()) {
        resultsBody += " (id=" + tool_id + ")";
      }
      resultsBody += ": " + tool_result;
      perCallIds.push_back(tool_id);
      perCallResults.push_back(tool_result);
    }

    // ----- Append assistant echo + tool results, then loop -------------------
    if (nativeToolBatch) {
      // Native (OpenAI) flow: the assistant turn carries the raw tool_calls
      // array; each result is its own role:"tool" message keyed by id.
      Json::Value assistantEcho;
      assistantEcho["role"] = "assistant";
      if (nativeTurnText.empty()) {
        assistantEcho["content"] = Json::Value();  // null content + tool_calls
      } else {
        assistantEcho["content"] = nativeTurnText;
      }
      assistantEcho["tool_calls"] = nativeToolCallsRaw;
      messages.append(assistantEcho);
      for (std::size_t i = 0; i < perCallResults.size(); ++i) {
        Json::Value toolMsg;
        toolMsg["role"] = "tool";
        toolMsg["tool_call_id"] = perCallIds[i];
        toolMsg["content"] = perCallResults[i];
        messages.append(toolMsg);
      }
      continue;  // next serve iteration
    }

    // Envelope (manual-tool) flow: the assistant echo is the raw envelope
    // JSON string the model emitted (so the model sees its own prior
    // tool-call turn correctly framed); the synthetic-envelope fallback for
    // a degenerate native response also arrives here (nativeToolBatch=false
    // there because envelope repair... see branch above).
    Json::Value priorAssistant;
    priorAssistant["role"] = "assistant";
    priorAssistant["content"] = contentStr;
    messages.append(priorAssistant);

    resultsMsg["content"] =
        "Tool results:\n" + resultsBody +
        "\nPlease use these results to answer the user.";
    messages.append(resultsMsg);

    // Loop back: send the request again with the embedded tool results. The
    // response_format + strict envelope mean the model will now emit either
    // another tool-call envelope (if it needs more tools) or a final reply.
  }

  // If we burned through all iterations with tool_calls never settling, the
  // loop exits without content set from the final reply — surface that.
  // Envelope-wrapped: the caller is a strict-envelope consumer and the
  // user should see the actual reason, not the generic "(no valid response)".
  if (content.empty() && iteration >= MAX_TOOL_ITERATIONS) {
    content = makeErrorEnvelope("Error: tool-call loop exhausted maximum iterations (" +
                                std::to_string(MAX_TOOL_ITERATIONS) + ")");
  }

  curl_easy_cleanup(curl);

  if (ctxManager_ && !currentSessionId_.empty()) {
    long long now =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    Message userMessage;
    userMessage.role = "user";
    userMessage.content = prompt;
    userMessage.timestamp = now;
    ctxManager_->addMessage(currentSessionId_, userMessage);
    Message assistantMessage;
    assistantMessage.role = "assistant";
    // Extract readable text from the response envelope so the assistant row
    // stores what the agent actually said (joined message[] strings), not the
    // raw envelope JSON `{"messages":[...],"tool_calls":[]}` that
    // getHistory would replay as noise. Error-path strings and raw-text
    // degenerate replies pass through unchanged (see the helper).
    assistantMessage.content = extractReadableAssistantText(content);
    assistantMessage.timestamp = now;
    ctxManager_->addMessage(currentSessionId_, assistantMessage);
    // No prune: let the db grow. The context bound is MODEL-DRIVEN (token
    // budget at getHistory() time, token compaction on overflow). Pruning
    // here was deleting potentially-referenced history; the request size
    // was never bounded by keepCount in the first place (a single assistant
    // tool-call echo could be many KB). If a hard cap is ever needed, call
    // pruneOldMessages() from an explicit admin command — not on every turn.
  }

  return content;
}

std::string LlamaClient::generateRaw(const std::string& prompt,
                                    const std::string& systemPrompt,
                                    const std::string& role) {
  // NO ROLE ✓ — the general chat pool ✓ (the compaction summarizer rides it
  // ✓ — the call is on a user's critical path ✓ and must never be refused
  // because a role pool is unconfigured ✓).
  if (role.empty()) {
    Logger::log("[raw-call] role=general pool=chat", Logger::INFO,
                "llama_client");
    return doRawGenerate(prompt, systemPrompt, nullptr);
  }

  // THE ROLE-DISPATCHED POOL ✓ (2026-11-18 ✓ — the live distiller ✓): the
  // providers RESERVED for this role ✓ (the bot's clients.json shape ✓).
  // The snapshot is taken under mutex_ ✓ (the config can be reloaded while
  // the background capture thread runs ✓).
  std::vector<Provider> pool;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    pool = nexus::roleProviderPool(config_.providers, role);
  }
  if (pool.empty()) {
    // HONEST ERROR ✓ — the call never silently borrows the chat rotation ✓
    // (a thinking model would burn the raw-call budget and time out ✓ —
    // the live failure ✓).
    Logger::log("[raw-call] role=" + role +
                    " — NO provider is configured for that role (the call is "
                    "refused; add a provider block with \"role\": \"" + role +
                    "\")",
                Logger::WARN, "llama_client");
    return "Error: no provider configured for role '" + role + "'";
  }
  // THE CALL'S SHAPE, OBSERVABLE ✓ (the operator's ask ✓): which endpoint
  // answers the role ✓, which model ✓, and whether thinking is off ✓ (the
  // distiller's contract ✓ — the JSON array must not be polluted by
  // chain-of-thought ✓).
  const Provider& first = pool.front();
  Logger::log("[raw-call] role=" + role + " providers=" +
                  std::to_string(pool.size()) + " first=" +
                  (first.name.empty() ? std::string("<unnamed>") : first.name) +
                  " model=" + first.model + " thinking=" +
                  (first.disableThinking ? "off" : "on"),
              Logger::INFO, "llama_client");
  // The role's OWN rotator ✓ — the chat rotation stays untouched ✓ (the
  // bot's contract ✓).
  ApiKeyRotator roleRotator(std::move(pool));
  return doRawGenerate(prompt, systemPrompt, &roleRotator);
}

std::string LlamaClient::compactedHistorySummary(const std::string& sessionId,
                                                 const std::vector<Message>& overflow,
                                                 const std::string& prevSummary) {
  if (overflow.empty() || sessionId.empty()) return "";

  std::vector<nexus::CompactionMsg> cmsgs;
  cmsgs.reserve(overflow.size());
  for (const auto& m : overflow)
    cmsgs.push_back({m.id, m.role, m.content});

  std::string summary;
  try {
    // Plain-prose summary via the main provider pool (no response_format, no
    // role filtering). A summary must be prose; callers reject JSON-looking
    // summaries below. prevSummary non-empty = the consolidating update
    // (Task 3): ONE consolidated checkpoint replaces the stack.
    summary = generateRaw(nexus::buildCompactionPrompt(cmsgs, prevSummary));
  } catch (...) {
    Logger::log("Context compaction: summarizer call threw; the caller "
                "keeps its previous shape",
                Logger::WARN, "llama_client");
    return "";
  }
  // Strip the strict-envelope habit some models carry: a summary that came
  // back as JSON or empty is treated as failure (graceful degradation).
  if (!summary.empty()) {
    std::string trimmed;
    for (char ch : summary) {
      if (!std::isspace(static_cast<unsigned char>(ch))) trimmed += ch;
    }
    if (trimmed.size() < 32 || trimmed.front() == '[' || trimmed.front() == '{')
      summary.clear();
  }
  if (summary.empty()) {
    Logger::log("Context compaction: empty/invalid summary; the caller "
                "keeps its previous shape",
                Logger::WARN, "llama_client");
    return "";
  }

  return summary;
}

// One-shot raw LLM call over the main provider pool. No conversation history,
// no tool-call loop, no response_format, no envelope post-processing. Just
// system + user -> raw response body. Bypasses the session-id guard from
// generate() (compaction has no single ongoing turn), so we don't take the
// early-return that generate()'s `currentSessionId_.empty()` check would fire.
/// THE REQUEST'S SHAPE, IN ONE LINE ✓ (2026-11-18 ✓ — the operator's ask
/// ✓): the message count ✓ + the roles ✓, whether the SEED reached this
/// request ✓ (the subagent handoff ✓ — the marker ✓ — with its fact count
/// ✓ and whether the parent's checkpoint rode along ✓), and nothing else.
/// The child's context is the SEED + the task ✓ — a copied history would
/// show a large message count ✓ (the raw copy was removed ✓).
std::string requestShapeSummary(const Json::Value& messages) {
  std::string roles;
  bool seed = false;
  std::string seedFormat;
  std::size_t seedFacts = 0;
  bool checkpoint = false;
  for (Json::ArrayIndex i = 0; i < messages.size(); ++i) {
    const Json::Value& m = messages[i];
    if (m.isMember("role")) {
      if (!roles.empty()) roles += ",";
      roles += m["role"].asString();
    }
    if (!m.isMember("content")) continue;
    const std::string c = m["content"].asString();
    const std::size_t p = c.find("[seed ");
    if (p == std::string::npos || seed) continue;
    seed = true;
    const std::size_t q = c.find(' ', p + 6);
    seedFormat = c.substr(
        p + 6, (q == std::string::npos ? c.size() : q) - (p + 6));
    const std::size_t f = c.find("## The parent's durable facts");
    if (f != std::string::npos) {
      std::size_t at = c.find('\n', f);
      while (at != std::string::npos && at + 1 < c.size() && c[at + 1] == '-') {
        ++seedFacts;
        at = c.find('\n', at + 1);
      }
    }
    checkpoint = c.find("## The parent's checkpoint") != std::string::npos;
  }
  std::string out = "msgs=" + std::to_string(messages.size()) +
                    " roles=[" + roles + "] seed=";
  if (!seed) {
    out += "absent";
  } else {
    out += seedFormat + " facts=" + std::to_string(seedFacts);
    if (checkpoint) out += " checkpoint=yes";
  }
  return out;
}

std::string LlamaClient::doRawGenerate(const std::string& prompt,
                                       const std::string& systemPrompt,
                                       const ApiKeyRotator* altRotator) {
  CURL* curl = curl_easy_init();
  if (!curl) return "Error: curl init failed";

  // THE CALLER'S SYSTEM PROMPT ✓ (2026-11-18 ✓ — the live run ✓). The
  // default is the compaction's neutral summarization prompt ✓ (the
  // compaction prompt embeds the expected plain-prose output ✓; this short
  // message pins "summarize, no extra commentary" ✓) — but a caller with a
  // DIFFERENT contract ✓ (the memory distiller ✓ — its JSON array ✓) must
  // pass its own ✓: the system prompt outranks the user message ✓, so the
  // shared default made the distiller answer with prose ✓ and the schema
  // gate dropped the span ✓ (the live NIM run ✓ — a false green against the
  // fake server ✓, which ignores the system prompt ✓).
  const std::string kRawSystem =
      systemPrompt.empty()
          ? std::string(
                "You summarize prior conversation history into concise plain "
                "prose. Output only the summary. Do not add commentary or "
                "JSON.")
          : systemPrompt;

  Json::Value messages(Json::arrayValue);
  Json::Value systemMsg;
  systemMsg["role"] = "system";
  systemMsg["content"] = kRawSystem;
  messages.append(systemMsg);

  Json::Value userMsg;
  userMsg["role"] = "user";
  userMsg["content"] = prompt;
  messages.append(userMsg);

  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);  // explicit: curl default

  // No response_format: a summary is prose. Ship an empty format block so
  // buildRequestBody omits response_format entirely.
  // `altRotator` — the role-dispatched pool ✓ (the distiller's ✓); null =
  // the general chat pool ✓.
  auto result = performWithRotation(curl, messages,
                                    Json::Value{},       // tools
                                    Json::Value{},       // no response_format
                                    /*sendToolChoice=*/false,
                                    /*stream=*/false,
                                    altRotator);
  curl_easy_cleanup(curl);

  // Unwrap the OpenAI/NIM chat-completion envelope: {"id":...,"choices":
  // [{"message":{"content":"<actual model output>"}}]}. Return the content.
  //
  // Failures (non-200, empty choices, missing content key, or JSON parse
  // error) propagate as an empty string so a transient transport hiccup
  // silently degrades to the plain sliding window (no failed turn).
  //
  // INFO diagnostics at each silent-return site (added 2026-07-29): five
  // sites below can return empty; we log on each so the operator can pin
  // the failing layer. No behavior change.
  auto bodyPreview = [](const std::string& body) {
    return body.size() > 200 ? body.substr(0, 200) + "..." : body;
  };
  if (result.httpCode != 200) {
    Logger::log("generateRaw: non-200 (http=" +
                std::to_string(result.httpCode) + ") body=" +
                bodyPreview(result.body),
                Logger::INFO, "memory-seed");
    return std::string();
  }
  Json::CharReaderBuilder readerBuilder;
  Json::Value root;
  std::string errs;
  std::istringstream iss(result.body);
  if (!Json::parseFromStream(readerBuilder, iss, &root, &errs)) {
    Logger::log("generateRaw: body JSON parse failed: " + errs +
                " | body preview: " + bodyPreview(result.body),
                Logger::INFO, "memory-seed");
    return std::string();
  }
  if (!root.isMember("choices") || root["choices"].empty()) {
    Logger::log("generateRaw: choices missing/empty | body preview: " +
                bodyPreview(result.body),
                Logger::INFO, "memory-seed");
    return std::string();
  }
  const Json::Value& message = root["choices"][0]["message"];
  if (!message.isMember("content")) {
    Logger::log("generateRaw: message.content missing | message preview: " +
                bodyPreview(message.toStyledString()),
                Logger::INFO, "memory-seed");
    return std::string();
  }
  const std::string& content = message["content"].asString();
  Logger::log("generateRaw: ok, content=" + bodyPreview(content),
              Logger::INFO, "memory-seed");
  return content;
}

// ============================================================================
// processAsyncBatch — libcurl-multi dispatch loop (spec §2.3, §3, §8 Step 4)
// ============================================================================
//
// Replaces the single-threaded generate() loop with a
// curl_multi_perform-driven dispatch loop. The inference thread reads
// PromptRequests off the mailbox, builds an InflightRequest for each
// (system-prompt construction + first HTTP round preparation), and
// drives libcurl's internal poll to overlap in-flight HTTP transfers across
// the requests that fit under kMaxInflight.
//
// kMaxInflight=1 routing (Step 4): exactly one PromptRequest is in the multi
// at a time. The OUTER HTTP transfer of that request goes through the multi
// handle; subsequent tool-call iterations stay serialized per-request inside
// stepInflight's continuation (matching spec §3.1: one prompt's tool-call
// iterations MUST stay sequential). Behaviour is equivalent to today's
// synchronous generate(); the multi handle is the NEW PATH this step wires in
// so Step 5's kMaxInflight raise is a one-line knob bump rather than a
// re-architecture.
//
// Memory note (project_async_generate_backpressure_fix): the prior
// per-request detached-worker attempt was REVERTED for UAF-on-stop; this
// design adds ZERO new application threads, so stop() reaping is
// curl_multi_cleanup + curl_easy_cleanup for any in-flight handle — no
// std::thread join needed because no thread was spawned.

// Per-request appdata stall computation (2026-09-28): the deadline is the
// ms remaining until the OLDEST live streaming request exceeds its silence
// budget (SseState::stallBudgetMs, from Provider::stallTimeoutS — 60s by
// default, raised for slow-TTFB reasoning endpoints) without visible data
// (armedAt/lastTouch on its SseState). 0 = no live stream.
// REQUEST-SCOPED — a child generate() on this worker can no longer disarm
// or refresh the parent's watch (the 16m33s hang root cause).
namespace {
// InflightPhase is a nested LlamaClient type — alias it for the helper.
using IP = LlamaClient::InflightPhase;
template <typename Req>
long long appdataStallDeadlineMs(const std::list<Req>& inflight) {
  long long best = 0;
  const auto now = std::chrono::steady_clock::now();
  for (const auto& r : inflight) {
    if (r.phase != IP::InflightHTTP || !r.streamRequest || !r.sseState)
      continue;
    const auto last = std::max(r.sseState->armedAt, r.sseState->lastTouch);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last);
    const long long budget =
        r.sseState->stallBudgetMs > 0 ? r.sseState->stallBudgetMs : 60000;
    const long long remain = budget - elapsed.count();
    const long long clamped = remain < 1 ? 1 : remain;
    if (best == 0 || clamped < best) best = clamped;
  }
  return best;
}
}  // namespace

static std::atomic<uint64_t> sNextReqId{1};

LlamaClient::InflightRequest::~InflightRequest() = default;
LlamaClient::InflightRequest::InflightRequest(InflightRequest&&) noexcept
    = default;

LlamaClient::~LlamaClient() {
  // External-drive cleanup (P3): in-flight requests must be detached and
  // freed BEFORE the multi dies (libcurl requires removing easies first;
  // a cancel mid-wave destroys clients with live turns — review I4: the
  // easy handles, their header slists, and any multi membership leak
  // otherwise).
  if (externalMulti_) {
    for (auto& r : inflight_) {
      if (r.easy) {
        curl_multi_remove_handle(externalMulti_, r.easy);
        if (r.attemptHeaders) {
          curl_slist_free_all(r.attemptHeaders);
          r.attemptHeaders = nullptr;
        }
        curl_easy_cleanup(r.easy);
        r.easy = nullptr;
      }
    }
    inflight_.clear();
    curl_multi_cleanup(externalMulti_);
    externalMulti_ = nullptr;
  }
}

void LlamaClient::pumpCore(CURLM* multi, const ReplySink& replySink,
                            const TurnSink& turnSink) {
// 3. Kick off any requests still at BuildingBody. stepInflight for a
// BuildingBody request does the first buildAndStartAttempt + transitions
// to InflightHTTP (returning true so we curl_multi_add_handle here). It
// can also reach Done immediately (e.g. curl_easy_init failed inside
// stepInflight, or perRequestRotator couldn't be instantiated) in which
// case we emit + cleanup here.
//
// We walk this every outer iteration because the drain loop above can add
// 0..kMaxInflight new BuildingBody requests per cycle; without this kick
// path they'd never see their first HTTP flight fire.
for (auto it = inflight_.begin(); it != inflight_.end(); /* bumped in body */) {
  if (it->phase != InflightPhase::BuildingBody) { ++it; continue; }
  bool reAdd = false;
  try {
    reAdd = stepInflight(*it);
  } catch (const std::bad_alloc& e) {
    Logger::log(std::string("[dispatch] BuildingBody kick stepInflight "
                "threw bad_alloc: ") + e.what() +
                " session=" + it->sessionIdSnap + " iter=" + std::to_string(it->iteration),
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalContent = makeErrorEnvelopeString(
        std::string("Error: bad_alloc in BuildingBody phase (") + e.what() + ")");
  } catch (const std::exception& e) {
    Logger::log(std::string("[dispatch] BuildingBody kick stepInflight threw: ")
                + e.what() + " session=" + it->sessionIdSnap,
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalContent = makeErrorEnvelopeString(
        std::string("Error: ") + e.what() + " (BuildingBody phase)");
  }
  if (it->phase == InflightPhase::Done) {
    try {
      if (it->external) externalResult_ = it->finalContent;
      emitReplyAndLog(*it, replySink);
    } catch (const std::exception& e) {
      // emitReplyAndLog points the reply-sink emit + ctxManager row-write
      // tail; a length_error or bad_alloc there MUST NOT take the
      // inference thread down. We log the offender + skip the emit/db tail
      // for this one request (the response is already computed on
      // it->finalContent; the operator will see a partial or no reply for
      // this single turn, but the thread keeps serving other inflight_
      // requests).
      Logger::log(std::string("[dispatch] BuildingBody emitReplyAndLog threw: ")
                  + e.what() + " session=" + it->sessionIdSnap,
                  Logger::ERROR, "llama_client");
    }
    if (it->easy) { curl_easy_cleanup(it->easy); it->easy = nullptr; }
    it = inflight_.erase(it);
    inFlightCount_.store(inflight_.size());
    // Turn-end edge: busy=0 only when the lane actually drained.
    if (inflight_.empty() && turnSink) turnSink(false);
  } else {
    if (reAdd) curl_multi_add_handle(multi, it->easy);
    ++it;
  }
}

// 3.5 Drive the multi: the wait returned because fds moved (or a
// deadline fired) — curl_multi_perform progresses every live transfer
// and queues completion messages for block 4. Without this the request
// sits unsent in the multi (the 2026-09-25 missing-perform hang).
{
  int stillRunning = 0;
  curl_multi_perform(multi, &stillRunning);
}

// 4. Pull completions. Each CURLMSG_DONE drives one stepInflight call for
// the request bound to that easy handle. stepInflight's return value
// tells the loop whether to re-add the easy handle (a new HTTP attempt:
// InflightHTTP, AwaitingRetryBackoff elapsed, or a tool-loop iteration
// re-arming with tool results) or to keep it parked (AwaitingRetryBackoff
// not yet elapsed — the backoff timer drives this in step 5 below). Done
// requests emit + cleanup here.
CURLMsg* msg = nullptr;
int msgsLeft = 0;
while ((msg = curl_multi_info_read(multi, &msgsLeft)) != nullptr) {
  if (msg->msg != CURLMSG_DONE) continue;
  CURL* easy = msg->easy_handle;
  CURLcode result = msg->data.result;
  auto it = std::find_if(inflight_.begin(), inflight_.end(),
                          [&](const InflightRequest& r){ return r.easy == easy; });
  if (it == inflight_.end()) continue;
  curl_multi_remove_handle(multi, easy);
  it->lastCurlRes = result;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &it->lastHttpCode);
  bool reAdd = false;
  try {
    reAdd = stepInflight(*it);
  } catch (const std::bad_alloc& e) {
    Logger::log(std::string("[dispatch] completion-pull stepInflight threw "
                "bad_alloc: ") + e.what() +
                " session=" + it->sessionIdSnap + " iter=" + std::to_string(it->iteration) +
                " httpCode=" + std::to_string(it->lastHttpCode),
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalContent = makeErrorEnvelopeString(
        std::string("Error: bad_alloc in post-HTTP phase (") + e.what() + ")");
  } catch (const std::exception& e) {
    Logger::log(std::string("[dispatch] completion-pull stepInflight threw: ")
                + e.what() + " session=" + it->sessionIdSnap +
                " httpCode=" + std::to_string(it->lastHttpCode),
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalContent = makeErrorEnvelopeString(
        std::string("Error: ") + e.what() + " (post-HTTP phase)");
  }
  if (it->phase == InflightPhase::Done) {
    try {
      if (it->external) externalResult_ = it->finalContent;
      emitReplyAndLog(*it, replySink);
    } catch (const std::exception& e) {
      // See BuildingBody-emit catch above: emitReplyAndLog's reply-sink
      // emit + ctxManager row-write tail can throw (string length_error
      // during envelope concat, or db-write bad_alloc). Localize the
      // damage: log + skip just this request's reply tail.
      Logger::log(std::string("[dispatch] completion-pull emitReplyAndLog threw: ")
                  + e.what() + " session=" + it->sessionIdSnap +
                  " httpCode=" + std::to_string(it->lastHttpCode),
                  Logger::ERROR, "llama_client");
    }
    // Free the post-I/O header list and reset the easy handle's HTTPHEADER
    // binding so no stale pointer survives into a future attempt (since
    // the easy is cleaned up here, this is purely hygiene).
    if (it->attemptHeaders) {
      curl_slist_free_all(it->attemptHeaders);
      it->attemptHeaders = nullptr;
    }
    curl_easy_cleanup(it->easy);
    it->easy = nullptr;
    inflight_.erase(it);
    inFlightCount_.store(inflight_.size());
    if (inflight_.empty() && turnSink) turnSink(false);  // lane drained
  } else if (reAdd) {
    curl_multi_add_handle(multi, easy);
  }
}

// 5. Re-arm retry-backoff timers that have elapsed. stepInflight's
// AwaitingRetryBackoff→BuildingBody transition (when the per-request
// perRequestRotator says "pool-wide cooldown elapsed") re-runs
// buildAndStartAttempt + sets phase to InflightHTTP. We own the multi
// re-add here.
auto now = std::chrono::steady_clock::now();
// Iterator loop (not range-for) so the catch paths below can ERASE the
// request on Done. The old code `continue`d with a Done entry still in
// inflight_: nothing ever matched it again (BuildingBody kick skips it,
// completion-pull needs a live easy, this block skips Done), so inflight_
// never emptied and the wait-selection above fell into the 10ms poll
// fallback forever — a permanent ~100Hz spin (~5% idle CPU after any
// backoff-path throw).
for (auto it = inflight_.begin(); it != inflight_.end(); /* bumped in body */) {
  auto& r = *it;
  if (r.phase == InflightPhase::AwaitingRetryBackoff &&
      r.retryReadyAt <= now) {
    // stepInflight from AwaitingRetryBackoff rotates to the next provider
    // + rebuilds the attempt body + transitions to InflightHTTP, returning
    // true to indicate the easy should be re-added to multi.
    bool reAdd = false;
    try {
      reAdd = stepInflight(r);
    } catch (const std::bad_alloc& e) {
      Logger::log(std::string("[dispatch] backoff re-arm stepInflight threw "
                  "bad_alloc: ") + e.what() +
                  " session=" + r.sessionIdSnap + " iter=" + std::to_string(r.iteration),
                  Logger::ERROR, "llama_client");
      r.phase = InflightPhase::Done;
      r.finalContent = makeErrorEnvelopeString(
          std::string("Error: bad_alloc in backoff re-arm phase (") + e.what() + ")");
      try {
        if (r.external) externalResult_ = r.finalContent;
        emitReplyAndLog(r, replySink);
      } catch (const std::exception& ee) {
        Logger::log(std::string("[dispatch] backoff re-arm (bad_alloc path) "
                    "emitReplyAndLog threw: ") + ee.what() + " session=" + r.sessionIdSnap,
                    Logger::ERROR, "llama_client");
      }
      if (r.easy) {
        curl_multi_remove_handle(multi, r.easy);
        curl_slist_free_all(r.attemptHeaders);
        r.attemptHeaders = nullptr;
        curl_easy_cleanup(r.easy);
        r.easy = nullptr;
      }
      it = inflight_.erase(it);
      inFlightCount_.store(inflight_.size());
      if (inflight_.empty() && turnSink) turnSink(false);
      continue;
    } catch (const std::exception& e) {
      Logger::log(std::string("[dispatch] backoff re-arm stepInflight threw: ")
                  + e.what() + " session=" + r.sessionIdSnap,
                  Logger::ERROR, "llama_client");
      r.phase = InflightPhase::Done;
      r.finalContent = makeErrorEnvelopeString(
          std::string("Error: ") + e.what() + " (backoff re-arm phase)");
      try {
        if (r.external) externalResult_ = r.finalContent;
        emitReplyAndLog(r, replySink);
      } catch (const std::exception& ee) {
        Logger::log(std::string("[dispatch] backoff re-arm (std::exception path) "
                    "emitReplyAndLog threw: ") + ee.what() + " session=" + r.sessionIdSnap,
                    Logger::ERROR, "llama_client");
      }
      if (r.easy) {
        curl_multi_remove_handle(multi, r.easy);
        curl_slist_free_all(r.attemptHeaders);
        r.attemptHeaders = nullptr;
        curl_easy_cleanup(r.easy);
        r.easy = nullptr;
      }
      it = inflight_.erase(it);
      inFlightCount_.store(inflight_.size());
      if (inflight_.empty() && turnSink) turnSink(false);
      continue;
    }
    if (reAdd) curl_multi_add_handle(multi, r.easy);
  }
  ++it;
}

// 5.5 Drive the multi before sleeping, then DRAIN completions: handles
// added/re-armed this iteration start connecting immediately, so the
// wait blocks on REAL fd activity — and a transfer that already FAILED
// (dead-port connect refused in milliseconds) must not sit unread in
// curl's queue through the whole wait (the dead-pool E2E, 2026-09-28:
// each rotation silently waited out the 60s appdata budget because
// block 4 only drains after the 3.5 perform). NEVER enter the wait
// with unprocessed completions.
{
  int stillRunning = 0;
  curl_multi_perform(multi, &stillRunning);
  CURLMsg* dm = nullptr;
  int dLeft = 0;
  while ((dm = curl_multi_info_read(multi, &dLeft)) != nullptr) {
    if (dm->msg != CURLMSG_DONE) continue;
    CURL* deasy = dm->easy_handle;
    auto dit = std::find_if(inflight_.begin(), inflight_.end(),
                             [&](const InflightRequest& r) {
                               return r.easy == deasy;
                             });
    if (dit == inflight_.end()) continue;
    curl_multi_remove_handle(multi, deasy);
    dit->lastCurlRes = dm->data.result;
    long dcode = 0;
    curl_easy_getinfo(deasy, CURLINFO_RESPONSE_CODE, &dcode);
    dit->lastHttpCode = dcode;
    bool dReAdd = false;
    try {
      dReAdd = stepInflight(*dit);
    } catch (const std::exception& e) {
      Logger::log(std::string("[dispatch] pre-wait drain stepInflight "
                  "threw: ") + e.what() + " session=" + dit->sessionIdSnap,
                  Logger::ERROR, "llama_client");
      dit->phase = InflightPhase::Done;
      dit->finalContent = makeErrorEnvelopeString(
          std::string("Error: ") + e.what() + " (pre-wait drain)");
    }
    if (dit->phase == InflightPhase::Done) {
      try {
        if (dit->external) externalResult_ = dit->finalContent;
        emitReplyAndLog(*dit, replySink);
      } catch (const std::exception& e) {
        Logger::log(std::string("[dispatch] pre-wait drain emit threw: ")
                    + e.what(), Logger::ERROR, "llama_client");
      }
      if (dit->easy) { curl_easy_cleanup(dit->easy); dit->easy = nullptr; }
      inflight_.erase(dit);
      inFlightCount_.store(inflight_.size());
      if (inflight_.empty() && turnSink) turnSink(false);
    } else {
      if (dReAdd) curl_multi_add_handle(multi, dit->easy);
    }
  }
}
}

void LlamaClient::handleAppdataExpiry(CURLM* multi,
                                     const ReplySink& replySink,
                                     const TurnSink& turnSink) {
// 0.5 Appdata-stall expiry (the 08:20 kimi-k3 case): the wait budgeted
// the deadline; on expiry the stalled streaming request takes the SAME
// rotate-once/honest-error chain as the curl LOW_SPEED zombie guard —
// the watchdog exists because keepalives defeat that guard.
if (appdataStallDeadlineMs(inflight_) <= 1) {
  for (auto reqIt = inflight_.begin(); reqIt != inflight_.end(); ++reqIt) {
    auto& r = *reqIt;
    if (r.phase != InflightPhase::InflightHTTP || !r.streamRequest ||
        !r.sseState)
      continue;
    const auto last = std::max(r.sseState->armedAt, r.sseState->lastTouch);
    const long long budget =
        r.sseState->stallBudgetMs > 0 ? r.sseState->stallBudgetMs : 60000;
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - last)
            .count() < budget)
      continue;  // a different request expired; only the oldest fires
    Logger::log("[async-http] appdata stall (req=" +
                    std::to_string(r.reqId) + " no visible data for " +
                    std::to_string(budget / 1000) + "s) — rotating",
                Logger::WARN, "llama_client");
    // Operator rule (2026-09-28): walk ALL providers before erroring —
    // each silent budget advances to the next one; the honest envelope
    // comes only when the rotator has exhausted the pool. A stalled
    // provider is not a verdict on the pool.
    ++r.sseZombieRotations;
    const bool tryNext = r.perRequestRotator->onRateLimited(std::nullopt);
    if (tryNext) {
      curl_multi_remove_handle(multi, r.easy);
      Provider p = r.perRequestRotator->currentProvider();
      buildAndStartAttempt(r, p);  // re-arms the per-request stall clock
      r.phase = InflightPhase::InflightHTTP;
      curl_multi_add_handle(multi, r.easy);
      break;
    }
    // Pool exhausted: honest envelope, never a truncated reply-as-success.
    // DRAIN INLINE (2026-09-28, the 23-minute hang): a request killed
    // OUTSIDE the completion-pull never generates a CURLMSG_DONE, so a
    // bare phase=Done parks it in `inflight_` forever — no appdata
    // deadline, no wait wake, the UI spins until the 1h safety cap.
    // Emit + cleanup + erase here, mirroring the pre-wait drain.
    curl_multi_remove_handle(multi, r.easy);
    r.phase = InflightPhase::Done;
    r.finalContent = makeErrorEnvelopeString(
        "stream stalled (no data for " + std::to_string(budget / 1000) +
        "s); all providers exhausted");
    try {
      if (r.external) externalResult_ = r.finalContent;
      emitReplyAndLog(r, replySink);
    } catch (const std::exception& e) {
      Logger::log(std::string("[dispatch] stall-drain emit threw: ") +
                      e.what(),
                  Logger::ERROR, "llama_client");
    }
    if (r.easy) {
      curl_easy_cleanup(r.easy);
      r.easy = nullptr;
    }
    inflight_.erase(reqIt);
    inFlightCount_.store(inflight_.size());
    if (inflight_.empty() && turnSink) turnSink(false);
    break;
  }
}
}

void LlamaClient::enqueueRequestImpl(PromptRequest& req, CURLM* multi,
                                       const ControlSink& controlSink,
                                       const TurnSink& turnSink,
                                       bool external) {

  // Control messages (kind=Control) are control-plane verbs — route them
  // to the caller's ControlSink in mailbox order (synchronous, in-line;
  // they never become inflight_ HTTP turns). Prompts proceed to the
  // turn admission below.
  if (req.kind == PromptRequest::Kind::Control) {
    if (controlSink) {
      controlSink(req.prompt);
    } else {
      Logger::log("[async-batch] control message dropped (no controlSink): " +
                      req.prompt,
                  Logger::WARN, "llama_client");
    }
    return;
  }
  if (req.prompt.empty()) return;

  // === Per-request setup is wrapped in try/catch ========================
  // Prompt assembly below runs at enqueue time (spec §3.7). A length_error
  // or bad_alloc from any of it MUST NOT take the inference thread down —
  // we drop just THIS PromptRequest and let the next enqueue re-enter with
  // a clean slate. The easy handle is allocated before the try and freed
  // on the throw path; on the no-throw path ownership moves into ireq.
  CURL* rawEasy = curl_easy_init();
  if (!rawEasy) {
    Logger::log("processAsyncBatch: curl_easy_init failed; dropping req",
                Logger::WARN, "llama_client");
    return;
  }
  try {
    // Per-request setup mirroring the synchronous generate() inline work.
    //
    // === Step 5 SNAPSHOT, NOT SETTER ========================================
    // The synchronous path mutated `this` (currentSessionId_,
    // currentUser_) before each generate() call so the LLM call could read them
    // off the LlamaClient globals. Under N=4 concurrency a request B's setters
    // firing between request A's setup and A's HTTP flight would clobber A's
    // perspective. Instead we snapshot everything the coroutine needs onto
    // `ireq.*Snap` and the coroutine reads ONLY off `req.*Snap`. The LlamaClient
    // globals stay untouched mid-flight; setter calls from the caller's admin
    // command path land on the next dispatch cycle, never on a mid-flight req.
    InflightRequest ireq;
    ireq.reqId = sNextReqId.fetch_add(1, std::memory_order_relaxed);
    ireq.sessionIdSnap = currentSessionId_;
    ireq.prompt = req.prompt;
    ireq.easy = rawEasy;
    rawEasy = nullptr;  // ownership transferred to ireq
    ireq.multi = multi;

    // === Freeze the mutable config snapshot under mutex_ ==================
    // Same snapshot generate() takes (llama_client.cpp:911-924) — concurrent
    // admin setters can't race with our reads; the lock is released
    // immediately, never held across curl multi work.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ireq.cfgSnap = config_;
      ireq.systemPromptSnap = systemPrompt_;
      ireq.responseFormatSnap = responseFormat_;
      // StreamSink snapshot: the SseState's sink pointer must survive the
      // whole turn, so it's frozen onto the request (like cfgSnap) rather
      // than reading this->streamSink_ at delta-arrival time.
      ireq.streamSinkSnap = streamSink_;
    }

    // A prompt turn carries the user's text AS-IS (the qt-irc-test
    // "User: <nick>" envelope sidebar was IRC-specific; the model should
    // see the operator's raw text in this role).
    ireq.fullPrompt = req.prompt;

    ireq.phase = InflightPhase::BuildingBody;
    ireq.external = external;  // P3: external turns capture at Done
    inflight_.push_back(std::move(ireq));
    inFlightCount_.store(inflight_.size());
    Logger::log("[async-batch] inflight_ add size=" +
                    std::to_string(inflight_.size()),
                Logger::DEBUG, "llama_client");
    if (turnSink) turnSink(true);  // turn admitted → UI busy
    // CRITICAL: a fresh turn must CLEAR any latched operator cancel —
    // generate() does this at entry (resetCancel()), but the async
    // admission path never did, so one Esc permanently poisoned the
    // progress callback: every subsequent request aborted at its first
    // progress tick with "CURL error: request failed". The steer-abort
    // latch is cleared here too (paired guard to steer()'s live-flight
    // check).
    resetCancel();

    // Step 5: the request is now in `inflight_` at phase BuildingBody. The
    // completion-pull loop below calls stepInflight for it on the very next
    // iteration, which fires buildAndStartAttempt + curl_multi_add_handle
    // and transitions to InflightHTTP. The synchronous-continuation seam
    // from Step 4 is gone — multi is the only HTTP dispatcher now.
  } catch (const std::bad_alloc& e) {
    Logger::log(std::string("[drain] per-request setup threw bad_alloc: ")
                + e.what() + " — dropping this one PromptRequest, thread continues",
                Logger::ERROR, "llama_client");
    if (rawEasy) { curl_easy_cleanup(rawEasy); }
    // Sleep 100ms so a runaway OOM-per-prompt loop doesn't hot-spin.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  } catch (const std::exception& e) {
    Logger::log(std::string("[drain] per-request setup threw: ") + e.what()
                + " — dropping this one PromptRequest, thread continues",
                Logger::ERROR, "llama_client");
    if (rawEasy) { curl_easy_cleanup(rawEasy); }
    // Sleep 100ms so a runaway length_error-per-prompt loop doesn't hot-spin.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

}
void LlamaClient::processAsyncBatch(concurrency::Tid mailbox,
                                    const std::atomic<bool>& running,
                                    std::size_t kMaxInflight,
                                    ControlSink controlSink,
                                    TurnSink turnSink) {
  // Spec §8 Step 7: 0 → default of 4. Operators may bump or shrink the cap
  // via the call site (a future LlamaConfig knob can route through here).
  if (kMaxInflight == 0) kMaxInflight = 4;

  // Monotonic per-process request ID source. Lives for the lifetime of
  // processAsyncBatch (which is the entire inference-thread lifetime).
  // Assigning to ireq.reqId at drain time gives every
  // InflightRequest a stable identifier the dispatch-loop and stepInflight
  // error paths can print so the operator can correlate multi-line logs
  // (drain → BuildingBody kick → InflightHTTP error → InflightRetryBackoff
  // → Done) to a single request under kMaxInflight=4 concurrency.

  CURLM* multi = curl_multi_init();

  // === Entry: capture the reply emit hook once before the dispatch loop
  // starts running. Subsequent setter calls can't race with a mid-flight
  // request — this local copy is immutable for the lifetime of the loop.
  ReplySink replySink;
  JobPumpHook jobPump;
  JobFdsHook jobFdsHook;
  JobDeadlineHook jobDeadlineHook;
  JobPumpHook subagentPump;
  JobFdsHook subagentFdsHook;
  JobDeadlineHook subagentDeadlineHook;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    replySink = replySink_;
    jobPump = jobPump_;
    jobFdsHook = jobFdsHook_;
    jobDeadlineHook = jobDeadlineHook_;
    subagentPump = subagentPump_;
    subagentFdsHook = subagentFdsHook_;
    subagentDeadlineHook = subagentDeadlineHook_;
  }

  // Container is std::list<InflightRequest>. List chosen because the
  // InflightRequest holds curl-bound pointers into its OWN std::string
  // members: CURLOPT_WRITEDATA=&req.responseBody, CURLOPT_HEADERDATA=
  // &req.retryAfterThisAttempt, CURLOPT_POSTFIELDS=req.requestBody.c_str(),
  // CURLOPT_HTTPHEADER=req.attemptHeaders (a curl_slist*). Under
  // kMaxInflight=4 a second PromptRequest may drain WHILE a first is mid-
  // HTTP-flight — if the backing store were a std::vector, the push_back
  // could reallocate + move every existing InflightRequest. The std::string
  // moves preserve heap buffers (libstdc++ steals them) but the curl
  // WRITEDATA/HEADERDATA pointers are bound to the std::string OBJECT'S
  // ADDRESS (not its buffer), so the move leaves curl writing into the
  // old, now-freed object memory → SEGV. List nodes have STABLE addresses:
  // push_back never moves existing elements, erase never shifts surviving
  // ones, and the curl-bound pointers stay valid across the entire HTTP
  // flight. The header comment at InflightRequest::perRequestRotator
  // (llama_client.h:~L359) prescribed std::list specifically for this —
  // it was relaxing to std::vector in the Step 5 push that introduced the
  // SEGV-under-concurrency bug.
  // P3: the inflight list is instance state now (shared with the
  // external-drive path). Cleared here for parity with the old call-local
  // list: a fresh processAsyncBatch call starts empty (residue can only
  // exist after a stopped loop).
  inflight_.clear();
  std::list<InflightRequest>& inflight = inflight_;
  // [wait] diagnostic state: the gate in block 6 emits on live-stream
  // transitions, not every return (per-return logging flooded ~25/sec).
  bool prevLiveStream = false;
  while (running.load()) {
    // 0. Background jobs (plans/2026-09-22 #5): pump live pipes/rings and
    // settle finished jobs at the top of EVERY iteration — busy turns
    // cycle through curl_multi_poll anyway (~20x/s), and the idle path
    // 0. Post-wake job maintenance: drain live pipes, reap, settle. Runs
    // after EVERY wait return — job-pipe readability is a first-class wake
    // event in the single wait below, so there is NO pump cadence and NO
    // polling: an idle job costs zero wakeups.
    if (jobPump) jobPump();
    if (subagentPump) subagentPump();  // background children (Task 2)

    // 0.5 Appdata-stall expiry (shared with the external-drive path).
    handleAppdataExpiry(multi, replySink, turnSink);
    // 1. Drain mailbox while we have headroom under kMaxInflight.
    //
    // Idle path: when NOTHING is in flight, block on the mailbox condvar via
    // concurrency::receive() so the worker sleeps until a real PromptRequest
    // lands — zero CPU while idle (the old receiveTimeout(0) poll + 50ms
    // curl_multi_poll spun the loop ~20x/sec because curl_multi_poll returns
    // immediately when there are no transfers). Blocking receive() is SAFE
    // only here, when inflight is empty: there is no outstanding HTTP whose
    // socket completion we must service, so we may sleep on the mailbox
    // without risk of starving a mid-flight transfer.
    //
    // Busy path: once a request is in flight we must drive curl_multi_poll
    // to service socket fd activity, so the drain uses a short non-blocking
    // receiveTimeout(0) poll and the multi-poll (below) owns the wait.
    // enqueueRequest performs the per-request setup (config snapshot, easy
    // handle alloc, push a BuildingBody InflightRequest). It is shared by BOTH
    // the drain loop below AND the park sites further down: the park's
    // receiveTimeout POPS the front mailbox message on wake
    // (messagequeue.hpp:505-506), so a prompt that arrives mid-park MUST be
    // enqueued here — silently discarding it was the request-loss bug where a
    // prompt submitted during a 429/5xx backoff vanished without a reply.
    auto enqueueRequest = [&](PromptRequest& req) {
      enqueueRequestImpl(req, multi, controlSink, turnSink, /*external=*/false);
    };

    // 1. Admission is CONSUME-ONLY — and the doorbell is eaten ONLY when
    // we can actually pop: the byte posted by send() is the wake event in
    // the wait below. Draining it while a message sits queued behind a
    // FULL inflight window is a lost wakeup (live 2026-10-02: a
    // mid-turn self_prompt enqueued while iter-1 streamed waited 3m44s
    // after turn close for an unrelated wake). Leaving the byte set when
    // we have no capacity makes the post-completion pass wake immediately
    // and pop. Zero polling — no timed receive anywhere (2026-09-24: the
    // receiveTimeout(0)/150ms-park loop was the idle-CPU spin).
    if (inflight.size() < kMaxInflight) {
      concurrency::MessageQueue::drainCurrentEvent();
      while (inflight.size() < kMaxInflight) {
        PromptRequest req;
        if (!concurrency::MessageQueue::instance().tryReceive(req)) break;
        enqueueRequest(req);
      }
    }

    pumpCore(multi, replySink, turnSink);
    // 6. THE single blocking wait — the ONLY place this thread ever parks.
    // Wake sources, all fd- or deadline-driven (zero polling):
    //   * mailbox doorbell (eventfd; send() posts a byte after enqueue)
    //   * curl sockets via `multi` (live HTTP transfers)
    //   * live background-job pipes (registered as CURL_WAIT_POLLIN so job
    //     output/EOF wakes us the instant bytes land — no pump cadence)
    //   * a real deadline, when one exists: the earliest retry-backoff
    //     retryReadyAt or a staged-kill grace expiry (jobDeadlineHook).
    //     The deadline IS the event — it fires once, the loop acts on it.
    // With no live events and no deadline the wait is effectively
    // unbounded (1h safety cap); idle CPU is zero.
    {
      std::vector<curl_waitfd> extra;
      extra.reserve(18);
      int ev = concurrency::MessageQueue::currentEventFd();
      if (ev >= 0) {
        curl_waitfd w;
        w.fd = (curl_socket_t)ev;
        w.events = CURL_WAIT_POLLIN;
        w.revents = 0;
        extra.push_back(w);
      }
      std::vector<int> jobFds;
      if (jobFdsHook) jobFdsHook(jobFds);
      if (subagentFdsHook) subagentFdsHook(jobFds);
      for (int fd : jobFds) {
        if (extra.size() >= 16) break;  // curl_waitfd array sanity cap
        curl_waitfd w;
        w.fd = (curl_socket_t)fd;
        w.events = CURL_WAIT_POLLIN;
        w.revents = 0;
        extra.push_back(w);
      }
      auto now = std::chrono::steady_clock::now();
      int waitMs = 3600000;  // ~1h safety net; real events wake instantly
      for (const auto& r : inflight) {
        if (r.phase == InflightPhase::AwaitingRetryBackoff &&
            r.retryReadyAt > now) {
          int ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                       r.retryReadyAt - now).count();
          if (ms < 1) ms = 1;
          if (ms < waitMs) waitMs = ms;
        }
      }
      if (jobDeadlineHook) {
        long long jd = jobDeadlineHook();  // 0 = no staged-kill pending
        if (jd > 0 && jd < (long long)waitMs) waitMs = (int)jd;
      }
      if (subagentDeadlineHook) {
        // Background children (Task 2): 0 = none live; otherwise the
        // earliest child deadline caps the wait so their pump fires.
        long long sd2 = subagentDeadlineHook();
        if (sd2 > 0 && sd2 < (long long)waitMs) waitMs = (int)sd2;
      }
      {
        long long sd = appdataStallDeadlineMs(inflight);  // 0 = none live
        if (sd > 0 && sd < (long long)waitMs) waitMs = (int)sd;
      }
      const auto waitStart = std::chrono::steady_clock::now();
      curl_multi_wait(multi, extra.empty() ? nullptr : extra.data(),
                      (unsigned)extra.size(), waitMs, nullptr);
      const long long blockedMs =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - waitStart)
              .count();
      // Stall diagnostics (2026-09-28, the 24-minute tomb): GATED to state
      // changes (2026-09-28 evening, handoff #13) — the unconditional
      // per-return form flooded the log at ~25 lines/sec during healthy
      // streaming (every curl fd wake is a wait return). Emits when a live
      // stream APPEARS, and when a wait consumes its FULL budget (nothing
      // woke it — the true stall signature, and the one case this line
      // exists to prove reached the wait).
      bool liveStream = false;
      for (const auto& r : inflight)
        if (r.phase == InflightPhase::InflightHTTP && r.streamRequest)
          liveStream = true;
      if (liveStream && (!prevLiveStream || blockedMs >= (long long)waitMs))
        Logger::log("[wait] blocked=" + std::to_string(blockedMs) +
                        "ms budget=" + std::to_string(waitMs) + "ms appdata=" +
                        std::to_string(appdataStallDeadlineMs(inflight)) +
                        "ms inflight=" + std::to_string(inflight.size()),
                    Logger::INFO, "llama_client");
      prevLiveStream = liveStream;
    }
  }

  // Cleanup: drain any still-in-flight requests at shutdown. Spec §5.1 soft
  // drain — we don't sleep here; the multi/easy cleanup is unconditional
  // since stop() is stop-the-world for the inference thread.
  for (auto& r : inflight) {
    if (r.easy) {
      if (r.multi) curl_multi_remove_handle(r.multi, r.easy);
      curl_slist_free_all(r.attemptHeaders);
      curl_easy_cleanup(r.easy);
      r.easy = nullptr;
    }
  }
  inflight.clear();
  inFlightCount_.store(0);
  curl_multi_cleanup(multi);
  Logger::log("processAsyncBatch: inference dispatch loop exiting",
              Logger::INFO, "llama_client");
}

// The typed session log's writer (Phase 2, 2026-11-12). The payload's
// surfaceOp goes FIRST for the surface events (the fold reads it with a
// scanner that takes the first match).
// The event payload's JSON (compact, no indentation — the log's rows are
// read back and folded, not displayed).
static std::string writeEventJson(const Json::Value& v) {
  Json::StreamWriterBuilder w;
  w["indentation"] = "";
  return Json::writeString(w, v);
}

std::string LlamaClient::surfacePayload(const Json::Value& body) {
  Json::StreamWriterBuilder w;
  w["indentation"] = "";
  return nexus::surfacePayload(Json::writeString(w, body));
}

long long LlamaClient::appendEvent(const std::string& sessionId,
                                   const std::string& type,
                                   const std::string& dataJson) {
  if (!ctxManager_ || sessionId.empty()) return 0;
  // The write is on the dispatch loop's thread (a WAL write ✓) — the probe
  // measures it (the log's cost is the engine's cost).
  cpu_probe::ScopeProbe probe("session_log_append");
  return ctxManager_->appendEvent(sessionId, type, dataJson);
}

// The message's text for the estimator AND the summarizer: the content
// plus the tool calls — the assistant's calls ARE part of what the model
// said ✓ (the native pairing ✓; without them the estimate missed 8 KB per
// round and the span came out empty ✓).
static std::string messageText(const nexus::ProjectedMessage& m) {
  std::string text = m.content;
  if (!m.toolCalls.empty()) text += "\n" + m.toolCalls;
  return text;
}

bool LlamaClient::compactSurface(const std::string& sessionId,
                                 long long window, int& attempts,
                                 long long compactionId, bool force) {
  if (!ctxManager_) return false;
  if (window <= 0) return false;  // the window never resolved — ship as is
  const long long reserved = config_.reservedContextTokens;

  // THE SURFACE (Phase 3): the log's fold — the model's view IS the log
  // now ✓. A session with no events yet (the first turn) has nothing to
  // compact ✓.
  const auto events = ctxManager_->getEvents(sessionId);
  if (events.empty()) return false;
  const auto fold = nexus::foldSession(events);
  if (!fold.ok) {
    Logger::log("[compaction] the fold rejected the log (" + fold.error +
                    ") — shipping the previous shape",
                Logger::WARN, "llama_client");
    return false;
  }
  const auto projected = nexus::projectSurface(fold);
  if (projected.size() < 2) return false;

  // THE VIEW: the conversation without the system node (the stable prefix
  // — it is never in a replaced range ✓).
  std::vector<nexus::CompactionMsg> view;
  std::vector<long long> nodeTokens(fold.nodes.size(), 0);
  for (std::size_t i = 0; i < projected.size() && i < fold.nodes.size(); ++i) {
    const auto& m = projected[i];
    if (m.role == "system") continue;
    view.push_back(nexus::CompactionMsg{m.seq, m.role, messageText(m)});
    nodeTokens[i] = nexus::estimateTokens(messageText(m));
  }
  if (view.empty()) return false;

  // THE OCCUPANCY: the provider's own count for the last request (the
  // measured baseline, anchored to the last shipped event's seq ✓) + the
  // growth since. The chars/4 estimate alone under-counts dense text ✓.
  long long occupancyFloor = -1;
  {
    cpu_probe::ScopeProbe probePlan("compaction_gate_plan");
    occupancyFloor = measuredOccupancyFloor(view);
  }
  long long total = 0;
  for (const auto& cm : view)
    total += nexus::estimateTokens(cm.content) +
             static_cast<int>(cm.role.size()) / 4 + 1;
  if (occupancyFloor > total) total = occupancyFloor;
  const long long ceiling = nexus::compactionCeiling(window, reserved);
  // THE FORCED PASS (/compact ✓): the ceiling check is bypassed ✓ — the
  // operator pays the round-trip on purpose ✓.
  if (!force && total < ceiling) return false;  // under the ceiling — ship as is

  // THE SPAN: the oldest conversation nodes, leaving the newest
  // keepTokens worth verbatim ✓.
  const auto span = nexus::selectCompactionSpan(
      fold.nodes, nodeTokens, nexus::compactionKeepTokens(window, reserved));
  if (span.empty()) return false;

  // THE ATTEMPT CAP (the review's finding): a refused or failed
  // compaction must not cost a blocking summarizer round-trip on EVERY
  // request of the turn ✓.
  if (!nexus::compactionAttemptAllowed(attempts, kCompactionAttemptBudget)) {
    Logger::log("[compaction] skipped: the turn already spent its "
                "compaction attempts (" + std::to_string(attempts) + ")",
                Logger::INFO, "llama_client");
    return false;
  }
  ++attempts;

  if (auto info = infoSinkSnapshot())
    info(force
             ? ("/compact: summarizing " + std::to_string(span.size()) +
                " older message(s)…")
             : ("compacting: context crossed the " +
                std::to_string(window / 1000) + "K token budget — " +
                "summarizing " + std::to_string(span.size()) +
                " older message(s)…"));

  // THE SUMMARY (an LLM call, nested in the same curl-multi batch). The
  // span's CONTENT is summarized ✓; the consolidating update embeds the
  // previous checkpoint ✓ (the durable table still holds it ✓).
  // The span's CONTENT (the projected messages carry the text ✓ — the
  // nodes carry the JSON payload ✗).
  std::vector<nexus::CompactionMsg> spanMsgs;
  std::vector<Message> overflowMsgs;
  spanMsgs.reserve(span.size());
  overflowMsgs.reserve(span.size());
  for (const auto& node : span) {
    nexus::CompactionMsg cm;
    cm.id = node.seq;   // the event's seq (the id field carries it ✓)
    cm.role = "user";
    for (const auto& pm : projected) {
      if (pm.seq == node.seq) {
        cm.role = pm.role;
        cm.content = messageText(pm);  // the text + the tool calls ✓
        break;
      }
    }
    spanMsgs.push_back(cm);
    Message m;
    m.id = cm.id;
    m.role = cm.role;
    m.content = cm.content;
    overflowMsgs.push_back(std::move(m));
  }
  // THE PREVIOUS CHECKPOINT: the SURFACE carries it ✓ — the prior
  // compaction's replacement is a surface node ✓, so the span's content
  // already holds its text ✓ and the summarizer consolidates it ✓. The
  // `compactions` table is a Phase-1 artifact (its covers_id names legacy
  // row ids ✗) — reading it here would double-count the checkpoint in the
  // baseline (the span holds it too ✓).
  const std::string prev;
  std::string summary;
  {
    cpu_probe::ScopeProbe probeSumm("compaction_gate_summarize");
    summary = compactedHistorySummary(sessionId, overflowMsgs, prev);
  }
  long long before = nexus::checkpointTokensEstimate(prev);
  for (const auto& cm : spanMsgs) before += nexus::estimateTokens(cm.content);
  const long long after = nexus::checkpointTokensEstimate(summary);

  // THE SMALLER-THAN-SHADOW GUARD: a summary that would GROW the context
  // is refused ✓ (the previous shape ships ✓).
  if (summary.empty() ||
      !nexus::summaryIsSmaller(summary, spanMsgs, prev)) {
    Logger::log("[compaction] refused: the summary is not smaller than "
                "the span it shadows; shipping the previous shape",
                Logger::WARN, "llama_client");
    if (auto info = infoSinkSnapshot())
      info("compaction skipped: the summary was not smaller than the "
           "conversation it replaces (keeping the previous context)");
    return false;
  }

  // THE COMMIT (Phase 3): the bracket + the REPLACEMENT. The replacement
  // is a user/message carrying the framed checkpoint and the range it
  // shadows ✓ — the fold splices that range out of the surface and the
  // log keeps the shadowed rows forever ✓.
  const long long startSeq = span.front().seq;
  const long long endSeq = span.back().seq;
  {
    Json::Value start;
    start["compactionId"] = Json::Int64(compactionId);
    appendEvent(sessionId, "compaction/start", writeEventJson(start));

    Json::Value sum;
    sum["compactionId"] = Json::Int64(compactionId);
    sum["summary"] = summary;
    sum["shadowedRange"]["start"] = Json::Int64(startSeq);
    sum["shadowedRange"]["end"] = Json::Int64(endSeq);
    Json::Value shadowed(Json::arrayValue);
    for (const auto& node : span) shadowed.append(Json::Int64(node.seq));
    sum["shadowedSeqs"] = shadowed;
    sum["shadowedTokenCount"] = Json::Int64(before);
    appendEvent(sessionId, "compaction/summary", writeEventJson(sum));

    // The replacement's payload: the surfaceOp FIRST ✓ (the fold's scanner
    // takes the first match ✓) and in the REPLACE form ✓ — the generic
    // surfacePayload helper writes an append ✓, so the op is spliced in here.
    Json::Value cited(Json::arrayValue);
    for (const auto& node : span) cited.append(Json::Int64(node.seq));
    Json::Value replBody;
    replBody["sourceEventSeqs"] = cited;
    replBody["role"] = "user";
    replBody["message"]["content"] = nexus::checkpointMessage(summary);
    const std::string replPayload =
        "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":" +
        std::to_string(startSeq) + ",\"endSeq\":" + std::to_string(endSeq) +
        "}," + writeEventJson(replBody).substr(1);
    appendEvent(sessionId, "user/message", replPayload);

    Json::Value end;
    end["compactionId"] = Json::Int64(compactionId);
    end["ok"] = true;
    appendEvent(sessionId, "compaction/end", writeEventJson(end));
  }

  // THE GAUGE: the new shape's occupancy, scaled by the session's
  // calibration factor ✓ (the provider's count ÷ our estimate ✓).
  {
    std::lock_guard<std::mutex> lock(mutex_);
    promptMeasurement_ = PromptMeasurement();
    long long rawNew = nexus::estimateTokens(summary);
    for (const auto& m : view)
      if (m.id > endSeq) rawNew += nexus::estimateTokens(m.content);
    usageTotals_.peakWindowTokens = std::max(
        nexus::calibratedOccupancy(rawNew, before, occupancyFloor), 1LL);
    // THE SNAPSHOT FOLLOWS THE GAUGE ✓ (2026-11-14): the compaction
    // lowered the peak ✓ — the durable snapshot must lower with it ✓ (a
    // restart seeded the PRE-compaction peak ✓ — the operator's live
    // report: 6% right after the compaction ✓, 66% again after --resume
    // ✓).
    persistUsageSnapshot(sessionId);
  }

  // THE REBUILD lives in the REQUEST path ✓ (compactIfNeeded ✓): the
  // forced path (/compact ✓) has no request to rebuild ✓ — the next
  // request reads the new surface from the log ✓ ✓.
  Logger::log("[compaction] checkpoint recorded: seqs " +
                  std::to_string(startSeq) + ".." + std::to_string(endSeq) +
                  " tokens " + std::to_string(before) + "->" +
                  std::to_string(after),
              Logger::INFO, "llama_client");
  if (auto info = infoSinkSnapshot()) {
    info("compacted " + std::to_string(span.size()) + " message(s) (~" +
         std::to_string(before) + " tokens) — the context is now this summary:");
    info(summary);
  }
  return true;
}

bool LlamaClient::compactIfNeeded(InflightRequest& req) {
  // THE GATE (the request path ✓): the shared core ✓ — the ceiling decides
  // ✓ (the forced path bypasses it ✓).
  if (!compactSurface(req.sessionIdSnap, req.cfgSnap.maxContextTokens,
                      req.compactionAttempts, req.turnId,
                      /*force=*/false))
    return false;

  // THE REBUILD: the request's messages = the projection of the NEW
  // surface ✓ (the fold applied the replacement ✓).
  const auto newEvents = ctxManager_->getEvents(req.sessionIdSnap);
  const auto newFold = nexus::foldSession(newEvents);
  if (!newFold.ok) return true;  // the log advanced; the request keeps its shape
  const auto newProjected = nexus::projectSurface(newFold);
  // The system message is the request's FIRST entry ✓ — the CURRENT
  // composed prompt ✓ (the logged one is the session's record ✓).
  const Json::Value systemMsg = req.messages[Json::Value::ArrayIndex(0)];
  req.messages = Json::Value(Json::arrayValue);
  req.msgRowIds.clear();
  req.checkpointMsgIndex = -1;
  req.messages.append(systemMsg);
  req.msgRowIds.push_back(0);
  for (const auto& m : newProjected) {
    if (m.role == "system") continue;
    Json::Value jsonMsg;
    jsonMsg["role"] = m.role;
    jsonMsg["content"] = m.content;
    if (!m.toolCalls.empty()) {
      Json::CharReaderBuilder rb;
      Json::Value calls;
      std::string errs;
      std::istringstream is(m.toolCalls);
      Json::parseFromStream(rb, is, &calls, &errs);
      if (calls.isArray() && !calls.empty()) jsonMsg["tool_calls"] = calls;
    }
    if (m.role == "tool") jsonMsg["tool_call_id"] = m.toolCallId;
    req.messages.append(jsonMsg);
    req.msgRowIds.push_back(m.seq);
    req.promptAnchorRowId = m.seq;
  }
  return true;
}

bool LlamaClient::compactNow(const std::string& sessionId) {
  // THE FORCED PASS (/compact ✓): the same core ✓ — the ceiling is
  // bypassed ✓ (the operator pays the round-trip on purpose ✓).
  long long window = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    window = config_.maxContextTokens;
  }
  if (window <= 0) {
    if (auto info = infoSinkSnapshot())
      info("the context window is unresolved for model '" + getModel() +
           "' — set inference.max_context_tokens; refusing to compact on a "
           "guessed window");
    return false;
  }
  int attempts = 0;  // the forced pass gets its own budget ✓
  const long long compactionId = nextTurnId();
  return compactSurface(sessionId, window, attempts, compactionId,
                         /*force=*/true);
}

bool LlamaClient::salvageFromContextOverflow(InflightRequest& req) {
  if (req.recoveredFromContextOverflow) return false;  // one try per request
  req.recoveredFromContextOverflow = true;

  // Rebuild: system + history (pruned) + live echo + prompt tail — reuse the
  // same skeleton BuildingBody produced, minus the summary call. This
  // lives next to the assembly seam; if messages[] has shrunk to nothing
  // meaningful, we still rewrite in place and the request goes again.
  Json::Value rebuiltMessages;
  rebuiltMessages.append(req.messages[0]);  // the system entry, verbatim
  // Prune the middle band: anything between the system row and the most
  // recent assistant echo. Convert in-place with the pruner's breadth order
  // (largest blob first), then re-append. The row ids ride along: a
  // dropped message must drop its id too, or the ids shift and the
  // checkpoint covers the wrong rows (the review's finding, 2026-11-12).
  std::vector<Json::Value> middle;
  std::vector<long long> middleIds;
  for (Json::ArrayIndex i = 1; i + 1 < req.messages.size(); ++i) {
    middle.emplace_back(req.messages[i]);
    middleIds.push_back(i < req.msgRowIds.size() ? req.msgRowIds[i] : 0);
  }
  std::vector<long long> rebuiltIds;
  rebuiltIds.push_back(req.msgRowIds.empty() ? 0 : req.msgRowIds[0]);
  for (std::size_t k = 0; k < middle.size(); ++k) {
    auto& m = middle[k];
    const long long id = middleIds[k];
    std::string content;
    if (m.isObject() && m.isMember("content"))
      content = m.get("content", "").asString();
    if (content.empty()) continue;  // dropped -> its id is dropped too
    // the pruner works on CompactionMsg rows: shrink the ones that look
    // like tool payloads (envelope with tool_calls, or "Tool result ..."),
    // char=token budget (kCompactionHeadroom covers the rest).
    if (content.size() > 8192 &&
        (content.find("\"tool_calls\"") != std::string::npos ||
         content.rfind("Tool result", 0) == 0)) {
      std::vector<nexus::CompactionMsg> one{
          nexus::CompactionMsg{0, m.get("role", "").asString(), content}};
      nexus::pruneToolResults(one);
      m["content"] = one[0].content;
    }
    rebuiltMessages.append(std::move(m));
    rebuiltIds.push_back(id);
  }
  rebuiltMessages.append(req.messages.back());  // the user prompt, verbatim
  if (!req.msgRowIds.empty())
    rebuiltIds.push_back(req.msgRowIds.back());
  req.messages = std::move(rebuiltMessages);
  req.msgRowIds = std::move(rebuiltIds);
  // Next attempt rebuilds the body off this trimmed array (the BuildingBody
  // branch is the one that serializes). The request stays alive.
  return true;
}

bool LlamaClient::stepInflight(InflightRequest& req) {
  // Writer reused across envelope construction — same indentation setting as
  // generate()'s writerBuilder (llama_client.cpp:1098).
  Json::StreamWriterBuilder writerBuilder;
  writerBuilder["indentation"] = "";
  Json::CharReaderBuilder readerBuilder;

  // Helper: wrap a plain-text message in the strict envelope so the caller
  // always parses a valid envelope. Mirrors generate():1106-1114.
  auto makeErrorEnvelope = [&](const std::string& msg) -> std::string {
    Json::Value synth;
    synth["messages"] = Json::Value(Json::arrayValue);
    Json::Value m;
    m["message"] = msg;
    synth["messages"].append(m);
    synth["tool_calls"] = Json::Value(Json::arrayValue);
    return Json::writeString(writerBuilder, synth);
  };

  // Validate the model's response against the response_format schema using
  // valijson when available, falling back to structural check otherwise.
  // The responseFormatSnap was captured at drain-time under mutex.
  auto isValidEnvelope = [&](const std::string& s) -> bool {
    return validateResponseAgainstSchema(s, req.responseFormatSnap);
  };

  // Steer drain (kimi-code semantics, sync-path parity): each steered line
  // becomes a user-role message on req.messages AND is persisted to the
  // conversation db; the InfoSink echo tells the UI it landed. `ids` (when
  // given) rides along so the request's row-id mapping stays aligned with
  // the messages array — a steered row IS a durable row.
  //
  // THE COALESCING (kimi parity, 2026-11-15): CONSECUTIVE OPERATOR steers
  // become ONE user message (the texts joined by "\n\n"). The operator's
  // rapid Ctrl+S presses are one intent; a flood of separate user turns
  // reorders the conversation and reads as spam to the model. A NOTICE (a
  // settle notice ✓) stays its own developer message and BREAKS the
  // operator run ✓ — the environment speaking must never be merged into
  // the operator's words.
  auto drainSteers = [&](Json::Value& msgs,
                         std::vector<long long>* ids = nullptr,
                         long long* anchor = nullptr) -> int {
    std::deque<SteerEntry> batch;
    {
      std::lock_guard<std::mutex> lk(steerMutex_);
      if (!steerQueue_.empty()) batch.swap(steerQueue_);
    }
    std::vector<nexus::SteerInput> inputs;
    inputs.reserve(batch.size());
    for (const auto& s : batch)
      inputs.push_back(nexus::SteerInput{s.text, s.notice, s.label});
    const std::vector<nexus::SteerGroup> groups = nexus::coalesceSteers(inputs);    for (const auto& g : groups) {
      // The NOTICE (a settle notice ✓) rides as a developer message in
      // the typed log — the environment speaking, not the operator (the
      // operator's steers are user messages ✓).
      const char* role = g.notice ? "developer" : "user";
      Json::Value um;
      um["role"] = role;
      um["content"] = g.text;
      msgs.append(um);
      // The event ✓ (the log's record of the injection ✓ — the legacy
      // conversation_history row is no longer written ✓).
      Json::Value ev;
      ev["role"] = role;
      ev["message"]["content"] = g.text;
      const long long seq =
          appendEvent(req.sessionIdSnap,
                      g.notice ? "developer/message" : "user/message",
                      surfacePayload(ev));
      if (ids) ids->push_back(seq);
      if (seq > 0 && anchor) *anchor = seq;
      Logger::log("steer injected: " + g.text, Logger::INFO, "llama_client");
      emitSteerEcho(g.notice, g.label, g.text);
    }
    return (int)groups.size();
  };

  switch (req.phase) {
  // ============================================================
  // BuildingBody — first entry OR re-entry after tool/nudge.
  // ============================================================
  case InflightPhase::BuildingBody: {
    if (!req.easy) {
      req.easy = curl_easy_init();
      if (!req.easy) {
        req.phase = InflightPhase::Done;
        req.finalContent = makeErrorEnvelope("Error: curl_easy_init failed");
        return false;
      }
    }

    // First-entry setup: instantiate the per-request rotator, build the
    // system prompt + messages[]. On subsequent entries (after ToolCallPending
    // or NudgePending have appended assistant echo + user turn) messages[] is
    // already populated and we skip straight to buildAndStartAttempt.
    if (!req.perRequestRotator) {
      // Seed at the GLOBAL rotator's current position: consecutive prompts
      // round-robin across the pool (qt-irc contract; the sync path honors
      // this via advanceForNextRequest — the async engine seeds here and
      // advances at terminal success).
      req.perRequestRotator = std::make_unique<ApiKeyRotator>(
          keyRotator_.keys(), keyRotator_.currentIndex());
      if (req.perRequestRotator->empty()) {
        req.phase = InflightPhase::Done;
        req.finalContent = makeErrorEnvelope("Error: no LLM providers configured");
        return false;
      }

      // ----- Build the system prompt with embedded tool vocab -------------
      // Mirrors generate()'s config snapshot. Local operator is admin;
      // systemPromptSnap, cfgSnap — LlamaClient globals are off-limits here.
      Json::Value toolsJson = toolManager_->getToolsJson(/*includeAdmin=*/true);
      // NATIVE tools: the tools array rides the REQUEST (buildRequestBody
      // ships it per-provider); the server teaches the model. The manual-
      // envelope contract below (teaching + vocab text) is manual-mode
      // only — teaching envelope JSON to a native request confuses the
      // model into hand-writing the very structure the transport handles.
      const bool nativeMode = req.cfgSnap.sendNativeTools;
      req.tools = toolsJson;  // shipped per-attempt when the provider opts in

      // System prompt comes ONLY from config (no fallback, no persona).
      std::string systemContent = req.systemPromptSnap;

      if (!nativeMode) {
        systemContent +=
            "\n\nThe JSON object MUST contain both \"messages\" and \"tool_calls\" arrays. "
            "To answer the user, put your reply text in messages[0].message and leave "
            "tool_calls empty: {\"messages\":[{\"message\":\"<reply>\"}],\"tool_calls\":[]}. "
            "To call a tool, leave messages empty and put the call in tool_calls: "
            "{\"messages\":[],\"tool_calls\":[{\"id\":\"call_1\",\"name\":\"<tool>\","
            "\"arguments\":\"{<json-args>\"}]}. The arguments field is a JSON STRING "
            "containing the args object, not the object itself. Do not write any text "
            "outside the JSON object.";
      }

      if (!nativeMode && toolsJson.isArray() && !toolsJson.empty()) {
        systemContent +=
            "\n\nTools (only call one when you genuinely need its data; otherwise just answer):\n";
        for (const auto& t : toolsJson) {
          const Json::Value& fn = t["function"];
          std::string name = fn.get("name", "").asString();
          std::string desc = fn.get("description", "").asString();
          std::string params;
          const Json::Value& props =
              fn.get("parameters", Json::Value()).get("properties", Json::Value());
          if (props.isObject()) {
            bool first = true;
            for (const std::string& p : props.getMemberNames()) {
              if (!first) params += ", ";
              params += p;
              first = false;
            }
          }
          std::string line = "- " + name;
          if (!desc.empty()) line += ": " + desc;
          if (!params.empty()) line += " (args: " + params + ")";
          systemContent += line + "\n";
        }
        systemContent +=
            "\nAfter a tool result comes back, you'll see it in the next user turn; "
            "then reply normally in messages[0].message.";
      }

      // ----- Build messages[] = system + surface + user -------------------
      // The log is the record (Phase 3): the messages come from the FOLDED
      // SURFACE ✓. The legacy conversation_history fetch is LAZY now ✓ —
      // the fallback path is its only consumer ✓ (a session with no events
      // yet ✓) — so a normal request does no legacy read at all ✓.
      //
      // Summarizer failure degrades to shipping verbatim — this runs on
      // the batch loop's thread, so the extra call only fires on
      // plan.needed (rare, cache-covered).
      req.messages = Json::Value(Json::arrayValue);
      req.msgRowIds.clear();
      req.checkpointMsgIndex = -1;
      Json::Value systemMsg;
      systemMsg["role"] = "system";
      systemMsg["content"] = systemContent;
      req.messages.append(systemMsg);
      req.msgRowIds.push_back(0);  // the system message is not a db row
      // THE TURN'S FIRST EVENT (Phase 2): turn/start, then the system
      // message (the surface's node 0 — once per session: a system change
      // is a REPLACEMENT, which lands with Phase 3's compaction on the
      // fold), then the operator's prompt.
      {
        const long long turnId = nextTurnId();
        req.turnId = turnId;
        Json::Value t;
        t["turn"] = Json::Int64(turnId);
        appendEvent(req.sessionIdSnap, "turn/start", writeEventJson(t));
        if (!ctxManager_ ||
            !ctxManager_->hasEventType(req.sessionIdSnap, "system/message")) {
          Json::Value s;
          s["role"] = "system";
          s["message"]["content"] = systemContent;
          appendEvent(req.sessionIdSnap, "system/message", surfacePayload(s));
        }
      }

      // THE CONVERSATION (Phase 3): the FOLDED SURFACE — the log is the
      // record ✓. The legacy history path is the FALLBACK (a session with
      // no events yet ✓ — the first turn of a fresh session ✓).
      bool shipped = false;
      {
        std::vector<nexus::ProjectedMessage> projected;
        cpu_probe::ScopeProbe probeSurface("surface_build");
        const auto events = ctxManager_->getEvents(req.sessionIdSnap);
        if (!events.empty()) {
          const auto fold = nexus::foldSession(events);
          if (fold.ok) {
            projected = nexus::projectSurface(fold);
          } else {
            Logger::log("[request-build] the fold rejected the log (" +
                            fold.error + ") — the legacy path",
                        Logger::WARN, "llama_client");
          }
        }
        Logger::log("[request-build] req=" + std::to_string(req.reqId) +
                        " session=" + req.sessionIdSnap +
                        " surface_msgs=" + std::to_string(projected.size()) +
                        " events=" + std::to_string(events.size()),
                    Logger::INFO, "llama_client");
        for (const auto& m : projected) {
          // The system node is the surface's node 0 — the request ships
          // the CURRENT composed system prompt ✓ (the logged one is the
          // session's record ✓; a system change is a replacement ✓).
          if (m.role == "system") continue;
          Json::Value jsonMsg;
          jsonMsg["role"] = m.role;
          jsonMsg["content"] = m.content;
          if (!m.toolCalls.empty()) {
            // THE NATIVE PAIRING: the assistant's tool calls ride with the
            // message ✓ (the model sees its own calls ✓).
            Json::CharReaderBuilder rb;
            Json::Value calls;
            std::string errs;
            std::istringstream is(m.toolCalls);
            Json::parseFromStream(rb, is, &calls, &errs);
            if (calls.isArray() && !calls.empty())
              jsonMsg["tool_calls"] = calls;
          }
          if (m.role == "tool") jsonMsg["tool_call_id"] = m.toolCallId;
          req.messages.append(jsonMsg);
          req.msgRowIds.push_back(m.seq);  // the event's seq ✓
          req.promptAnchorRowId = m.seq;   // the anchor is the surface's ✓
        }
        shipped = !projected.empty();
      }
      if (!shipped) {
        // NO LEGACY FALLBACK (the operator's ruling, 2026-11-13): the typed
        // log IS the record ✓ — the legacy conversation_history table is not
        // a source anymore ✓ (the request build ✓, the listing ✓, the
        // history tool ✓).
        //
        // A pre-log session keeps its legacy rows as a READ-ONLY ARCHIVE ✓
        // (they are never deleted ✓ — the operator's data ✓) — but they are
        // NOT the model's context ✓.
        //
        // The note is LOUD ✓: a silently empty context reads as a bug ✓
        // (the operator's "the history vanished" report shape ✓).
        const auto legacy = ctxManager_->getHistory(req.sessionIdSnap, 1);
        if (!legacy.empty()) {
          Logger::log("[request-build] the session predates the typed log; "
                      "its legacy rows are an archive only",
                      Logger::INFO, "llama_client");
          if (auto info = infoSinkSnapshot())
            info("this session predates the typed log — its earlier rows "
                 "are an archive, not the model's context (/export reads "
                 "them)");
        }
      }
      Json::Value userMsg;
      userMsg["role"] = "user";
      userMsg["content"] = req.fullPrompt;
      req.messages.append(userMsg);
      req.msgRowIds.push_back(0);  // the durable id lands after the persist
      // THE BUDGETED MEMORY INJECTION (the 2026-11-16 memory system
      // redesign, phase 4 §4 ✓): the memory block rides the SYSTEM prompt
      // ✓ — outside the compacted span ✓ — so it must be BOUNDED ✓ (the
      // 8192-byte cap became a TOKEN budget ✓) and RELEVANT ✓ (the
      // distilled records are selected by SIMILARITY to this turn's prompt
      // ✓ — not by recency ✓).
      //
      // It is composed HERE ✓ — per request ✓ — because only the request
      // path knows the query ✓ (the operator's prompt ✓). The operator's
      // explicit facts (the legacy KV ✓) come first ✓ (they are the
      // explicit instruction ✓); the distilled records fill what is left ✓.
      std::string memoryBlock;
      if (ctxManager_ && !req.sessionIdSnap.empty()) {
        memoryBlock = ctxManager_->buildMemoryBlock(
            req.sessionIdSnap, req.fullPrompt,
            nexus::kMemoryInjectionTokenBudget);
        if (!memoryBlock.empty() && req.messages.size() > 0) {
          std::string composed = req.messages[0]["content"].asString();
          composed += "\n\n";
          composed += memoryBlock;
          req.messages[0]["content"] = composed;
        }
      }
      // THE REQUEST'S SHAPE, OBSERVABLE ✓ (2026-11-18 ✓ — the operator's
      // ask ✓): the message count ✓ + the roles ✓, whether the SEED
      // reached this request ✓ (the subagent handoff ✓ — the marker ✓ —
      // with its fact count ✓), and whether the memory block rode it ✓.
      // The child's context is the SEED + the task ✓ — a copied history
      // would show a large message count ✓ (the raw copy was removed ✓).
      //
      // IT LOGS UNCONDITIONALLY ✓ (the child's client carries no
      // ContextManager ✓ — so the old gate skipped the child's request ✓
      // — exactly the request the operator wants to SEE ✓).
      Logger::log("[request-shape] req=" + std::to_string(req.reqId) +
                      " session=" + req.sessionIdSnap + " " +
                      requestShapeSummary(req.messages) + " memory=" +
                      (memoryBlock.empty()
                           ? std::string("none")
                           : std::to_string(memoryBlock.size()) + "B"),
                  Logger::DEBUG, "llama_client");
      // THE PROMPT'S EVENT (Phase 3): the log is the record ✓ — the
      // legacy conversation_history row is no longer written ✓ (the table
      // stays the backfill's source and a read-only archive ✓).
      //
      // REAL-TIME durability (2026-10-13's interrupt memory hole) is now
      // the EVENT: it lands before the first request goes out ✓, so an
      // operator cancel mid-turn keeps everything the turn did ✓.
      if (ctxManager_ && !req.sessionIdSnap.empty()) {
        Json::Value u;
        u["role"] = "user";
        u["message"]["content"] = req.fullPrompt;
        const long long promptSeq =
            appendEvent(req.sessionIdSnap, "user/message", surfacePayload(u));
        if (promptSeq > 0) {
          if (!req.msgRowIds.empty()) req.msgRowIds.back() = promptSeq;
          // THE ANCHOR (the measurement's base): the newest durable thing
          // this request ships — in the LOG's id space now ✓ (the seqs ✓).
          // A stale anchor made the next gate's delta count the current
          // turn's rows AGAIN (the measured count already includes them) —
          // the occupancy inflated per tool round and the compaction fired
          // on every exchange (the review's finding, 2026-11-12).
          req.promptAnchorRowId = promptSeq;
        }
      }

      // THE ORPHAN-STEER DRAIN (kimi parity, 2026-11-15): a steer that
      // arrived BEFORE this request was assembled (the operator pressed
      // Ctrl+S between the prompt submission and the request build) must
      // ride THIS request — not wait for the next step boundary, where it
      // would land after the model had already answered the prompt it
      // belongs with. Drained AFTER the prompt's event, so the log's order
      // is prompt → steer ✓ (and the surface for the NEXT turn reads it
      // from the log exactly once ✓).
      drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);

      // Reset per-request tool-call + nudge state (on a fresh request these
      // are already zero, but reset is idempotent and self-documents).
      req.iteration = 0;
      req.nudgeCount = 0;
      req.nudged = false;
      req.content.clear();
      req.firstTurnRaw.clear();

      // SSE streaming on the async path: owning SseState lives on the
      // InflightRequest (list-address-stable). streamRequest+sendStream gate
      // happens per-attempt inside buildAndStartAttempt; when the operator's
      // inference.stream is off this block leaves sseState null and the
      // attempt ships non-streaming (and the UI streams nothing).
      if (req.cfgSnap.stream) {
        if (!req.sseOwner) {
          req.sseOwner = std::make_unique<SseState>();
          req.sseOwner->sink = &req.streamSinkSnap;
        }
        req.sseState = req.sseOwner.get();
        req.streamRequest = true;
      }
    }  // end first-entry setup

    // THE COMPACTION GATE (opencode's shape, 2026-11-11): the check runs
    // BEFORE every request that ships a prompt — here it covers the turn's
    // first request AND every re-arm that comes back through this phase
    // (the nudge, the cancel drain, the steer re-arm). The tool round and
    // the length-continue call it at their own seams. A summarizer failure
    // degrades to shipping the previous shape — compaction never fails a
    // turn.
    compactIfNeeded(req);

    // THE REQUEST'S EVENTS (Phase 2): the step, the canonical envelope
    // (request/header — the occupancy's anchor is matched by it) and the
    // route (request/context). Log-only: the surface does not change.
    {
      const long long step = req.iteration + 1;
      Json::Value s;
      s["turn"] = Json::Int64(req.turnId);
      s["step"] = Json::Int64(step);
      appendEvent(req.sessionIdSnap, "step/start", writeEventJson(s));

      Json::Value h;
      h["config"] = req.cfgSnap.model + "|" +
                    std::to_string(req.cfgSnap.maxContextTokens) + "|" +
                    std::to_string(req.cfgSnap.temperature);
      Json::Value names(Json::arrayValue);
      if (req.tools.isArray())
        for (const auto& t : req.tools)
          names.append(
              t.get("function", Json::Value()).get("name", "").asString());
      h["tools"] = names;
      appendEvent(req.sessionIdSnap, "request/header", writeEventJson(h));

      Json::Value c;
      c["provider"] = req.perRequestRotator
                          ? req.perRequestRotator->currentProvider().name
                          : "";
      c["model"] = req.cfgSnap.model;
      appendEvent(req.sessionIdSnap, "request/context", writeEventJson(c));
    }

    // Arm the next HTTP attempt on the CURRENTLY-selected provider.
    // (on a 429 retry the rotator already advanced in AwaitingRetryBackoff.)
    Provider p = req.perRequestRotator->currentProvider();
    buildAndStartAttempt(req, p);
    req.phase = InflightPhase::InflightHTTP;
    return true;  // caller adds to multi
  }

  // ============================================================
  // InflightHTTP — an HTTP flight just completed.
  // ============================================================
  case InflightPhase::InflightHTTP: {
    long code = req.lastHttpCode;
    // Zombie-stream recovery (LOW_SPEED abort): the streaming attempt was
    // killed mid-stream by the stall guard. This is a TRANSPORT failure of
    // THIS attempt, not a verdict on the provider — LB idle-kills are
    // random and re-arming on the next provider in the pool gives a fresh
    // connection. Rotate exactly ONCE (single-flight cap via
    // sseZombieRotations): the abort is CURLE_OPERATION_TIMEDOUT with
    // headers already received, so code==200 here and without this
    // intercept the request would fall into the 200-OK path and emit a
    // TRUNCATED reply as success.
    // gotDone read below is the mid-stream test: guard + streamRequest +
    // non-null sseState.
    if (code == 200 && req.lastCurlRes == CURLE_OPERATION_TIMEDOUT &&
        req.streamRequest && req.sseState && !req.sseState->gotDone) {
      // Rotation budget available: rotate ONCE to the next provider
      // (single-flight cap via sseZombieRotations — a provider whose LB
      // reliably idle-kills long streams must not bounce the request
      // around the pool forever). This is a TRANSPORT failure of THIS
      // attempt, not a verdict on the provider — LB idle-kills are random.
      if (req.sseZombieRotations < 1) {
        ++req.sseZombieRotations;
        const bool tryNext = req.perRequestRotator->onRateLimited(std::nullopt);
        Logger::log("[async-http] zombie stream (req=" +
                        std::to_string(req.reqId) + " " +
                        httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                             req.lastCurlRes, req.easy,
                                             req.responseBody) +
                        ") — rotating to next provider",
                    Logger::WARN, "llama_client");
        if (tryNext) {
          // Re-arm INLINE (mirroring the AwaitingRetryBackoff exit at
          // 3415-3420): the completion-pull caller re-adds the easy to
          // multi on `return true`. Setting phase=BuildingBody with
          // `return false` would PARK the request — the BuildingBody kick
          // only runs at the top of the next dispatch-loop iteration, and
          // block 6's curl_multi_wait(1h) has no deadline budgeted for it,
          // so with an empty multi the worker strands the request on a
          // wake that never comes (unless some unrelated mailbox event
          // rescues it — masking the bug in interactive use).
          // buildAndStartAttempt frees + rebuilds attemptHeaders and
          // resetForAttempt()s the SseState fold; deltas already surfaced
          // to the UI before the stall simply re-stream on the new attempt.
          Provider p = req.perRequestRotator->currentProvider();
          buildAndStartAttempt(req, p);
          req.phase = InflightPhase::InflightHTTP;
          return true;  // caller re-adds to multi immediately
        }
      }
      // Budget spent (or pool exhausted): honest error, not a truncated
      // reply-as-success. The 200-OK path below would
      // synthesizeNonStreamingBody from the PARTIAL fold — silent
      // corruption; bailing here shows the operator what happened.
      Logger::log("[async-http] zombie stream (req=" +
                      std::to_string(req.reqId) + " " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody) +
                      ") — no rotation left, bailing",
                  Logger::WARN, "llama_client");
      req.phase = InflightPhase::Done;
      req.finalContent = makeErrorEnvelope(
          "stream stalled (no data for " +
          std::to_string((req.sseState && req.sseState->stallBudgetMs > 0
                              ? req.sseState->stallBudgetMs
                              : 60000) / 1000) +
          "s); rotation budget spent");
      return false;
    }
    if (code == 0) {
      // OPERATOR CANCEL (Esc): the progress callback aborted the in-flight
      // transfer on purpose — this is not a provider failure. Surfacing the
      // raw "CURL error" envelope painted a scary error as the agent's own
      // reply. Emit a quiet, honest note instead.
      if (isCancelRequested()) {
        Logger::log("[async-cancel] req=" + std::to_string(req.reqId) +
                        " aborted by operator",
                    Logger::INFO, "llama_client");
        // PENDING STEER DRAIN (the kimi turn-close contract — a turn must
        // never END with unconsumed steers; live 2026-10-19: an interrupt
        // dropped the operator's steered words on the floor). A cancel with
        // steers pending keeps the turn OPEN: drain them as the next user
        // messages and re-arm — the model answers the steer next round. A
        // SECOND Esc (no pending steers) closes the turn as before.
        if (steerPending() > 0) {
          const int n = drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);
          if (n > 0) {
            Logger::log("[async-cancel] req=" + std::to_string(req.reqId) +
                            " kept open: drained " + std::to_string(n) +
                            " pending steer(s); re-arming",
                        Logger::INFO, "llama_client");
            resetCancel();  // the operator's interrupt was consumed by the
                            // drain — a fresh request answers the steer
            req.phase = InflightPhase::BuildingBody;
            return false;  // BuildingBody kick re-arms a fresh attempt
          }
        }
        req.phase = InflightPhase::Done;
        req.finalContent = makeErrorEnvelope("(turn interrupted)");
        return false;
      }
      // No response from server (CURL error / connection failure). The
      // previous Step 4 path tried a 429-style rotation here, but the
      // synchronous generate():1127-1130 just breaks out with a CURL
      // error envelope. We mirror that — bail with the error envelope
      // rather than retry-through-rotation, since a 0 code means the
      // transport itself failed (DNS, TLS, refused), not a rate limit.
      //
      // Per operator feedback: the operator was flying blind
      // — only saw "CURL error: request failed (no response from server)"
      // with no HTTP status, no curl_easy result code, no effective URL,
      // no response body, and no request ID. Under kMaxInflight=4 the
      // operator couldn't tell whether two `[generate]` log entries were
      // one request retrying or two concurrent ones. Log the structured
      // diagnostic BEFORE the makeErrorEnvelope so the operator can grep
      // `[async-http]` and see the full picture *before* the truncated
      // version lands. lastCurlRes carries the actual CURLcode
      // (CURLE_URL_MALFORMAT, CURLE_COULDNT_RESOLVE_HOST, etc.) — never
      // CURLE_OK here because msg->data.result was non-zero to trigger
      // curl_multi_info_read's completion path with code==0.
      Logger::log("[async-http] CURL error: " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody));
      // Transient transport failures rotate through the pool (2026-09-27,
      // operator rule: this error must not surface in the TUI on a hiccup).
      // Pool-walk (2026-09-28): keep advancing while the rotator has
      // providers left — ALL attempts on ALL providers before erroring.
      // Cancel + config-class failures fall through fatal.
      if (isTransientCurlResult(req.lastCurlRes)) {
        ++req.transportRetries;
        const bool tryNext = req.perRequestRotator->onRateLimited(std::nullopt);
        Logger::log("[async-http] transient transport (curl=" +
                        std::to_string((int)req.lastCurlRes) +
                        ") rotate #" + std::to_string(req.transportRetries) +
                        " disposition=" +
                        (tryNext ? "rotate" : "pool-exhausted"),
                    Logger::INFO, "llama_client");
        if (tryNext) {
          Provider next = req.perRequestRotator->currentProvider();
          buildAndStartAttempt(req, next);
          req.phase = InflightPhase::InflightHTTP;
          return true;  // re-add the easy to multi
        }
        // Pool exhausted: qt-irc retry-driver shape — the reference
        // bounds TOTAL attempts at kMaxAttempts=10 (llama_client.cpp:1059
        // upstream; our sync path uses the same), NOT 2 passes. Back off
        // (backoffFor5xx curve) and retry the pool; the rotator resumes
        // at index 0 with a fresh round. Honest envelope after the 10th
        // attempt.
        constexpr int kMaxTransportAttempts = 10;  // matches kMaxAttempts
        if (req.transportRetries < kMaxTransportAttempts) {
          req.phase = InflightPhase::AwaitingRetryBackoff;
          req.retryReadyAt = std::chrono::steady_clock::now() +
                             nexus::backoffFor5xx((std::size_t)req.transportRetries);
          Logger::log("[async-http] transient transport pool exhausted — "
                      "backoff, attempt " +
                          std::to_string(req.transportRetries + 1) + "/" +
                          std::to_string(kMaxTransportAttempts),
                      Logger::INFO, "llama_client");
          return false;  // parked; the dispatch loop re-arms at the deadline
        }
      }
      req.phase = InflightPhase::Done;
      req.finalContent = makeErrorEnvelope("CURL error: request failed (no response from server)");
      return false;
    }
    if (code == 429 || code >= 500) {
      // Retryable failure — let ApiKeyRotator decide: rotate to next
      // provider immediately if the pool isn't exhausted, or signal
      // cooldown if it is. The hint is THIS attempt's Retry-After.
      auto retryAfterHint = ApiKeyRotator::parseRetryAfter(req.retryAfterThisAttempt);
      bool tryNext = req.perRequestRotator->onRateLimited(retryAfterHint);
      // Per operator feedback: structured log for retryable
      // HTTP failures so the operator can see which provider returned
      // 429/5xx, what the Retry-After header said (if any), and whether
      // the rotator is advancing to the next provider vs parking this
      // request on cooldown. The `retry_after=` field is the parsed
      // seconds-from-Retry-After header (0 if absent); `disposition=`
      // records the rotator's decision. Without this the operator only
      // saw "rate-limited" with no signal of WHICH provider failed or
      // whether the rotation actually advanced.
      std::string retryAfterStr = std::to_string(
          retryAfterHint.value_or(std::chrono::seconds(0)).count());
      Logger::log("[async-http] retryable " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody) +
                      " retry_after=" + retryAfterStr + "s" +
                      " disposition=" + (tryNext ? "rotate" : "cooldown"));
      if (tryNext) {
        // Pool not exhausted — rotate + re-arm immediately on the next
        // provider. We stay in the BuildingBody family: re-enter BuildingBody
        // (which skips the setup since perRequestRotator is already
        // instantiated + messages is populated) and fire a fresh attempt.
        Provider next = req.perRequestRotator->currentProvider();
        buildAndStartAttempt(req, next);
        req.phase = InflightPhase::InflightHTTP;
        return true;  // caller adds to multi
      }
      // Pool exhausted — sleep Retry-After (if origin sent one) or stepped
      // fallback, then retry. The dispatch loop's retry-backoff sweep will call
      // stepInflight again when retryReadyAt elapses (it stays at
      // AwaitingRetryBackoff until then). When the origin did NOT send
      // Retry-After (NIM's typical 429 shape — probe 2026-08-10:
      // {"status":429,"title":"Too Many Requests"} with no rate-limit hints),
      // use backoffFor429(req.rateLimitedAttempts++) so each consecutive
      // pool-exhausted entry waits progressively longer (1s, 2s, 4s, 8s, 16s,
      // 30s cap with ±20% jitter). Jitter decorrelates wake-ups so 4
      // concurrent in-flight requests that 429 together don't re-collide at
      // the next sliding-window tick. Matches driveHttpRetry's pool-exhausted
      // path (http_retry.cpp:65-78) — single source of truth for the curve.
      std::chrono::milliseconds waitMs;
      if (retryAfterHint) {
        auto waitSecs = req.perRequestRotator->currentRetryAfter(*retryAfterHint);
        waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitSecs);
      } else {
        waitMs = backoffFor429(req.rateLimitedAttempts++);
      }
      req.retryReadyAt = std::chrono::steady_clock::now() + waitMs;
      req.phase = InflightPhase::AwaitingRetryBackoff;
      return false;  // no immediate re-add
    }
    if (code != 200) {
      // Non-200, non-retryable (4xx other than 429). Bail with envelope.
      // Per operator feedback: log the structured diagnostic
      // — auth-class failures (401/403) are not handled by ApiKeyRotator
      // and the operator needs to see the response body to diagnose
      // (most providers return a JSON error object pinpointing the bad
      // API key / quota / model name). The body snippet cap at 300 chars
      // matches the [llm-raw] pattern at the ParsingReply branch; this
      // `hard-bail` disposition tag distinguishes from `rotate`/`cooldown`.
      Logger::log("[async-http] hard-bail " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           !req.responseBody.empty()
                                               ? req.responseBody
                                               : (req.sseState
                                                      ? req.sseState->rawHead
                                                      : std::string())));
      // 400-with-context-overflow: one deterministic salvage attempt (the
      // pruner in llama_client.cpp rewrite) then a re-arm; never loop.
      if (code == 400 && nexus::isContextLengthOverflow(code, req.responseBody) &&
          salvageFromContextOverflow(req)) {
        Logger::log("[async-http] context-overflow salvage for req=" +
                        std::to_string(req.reqId),
                    Logger::INFO, "llama_client");
        if (auto info = infoSinkSnapshot())
          info("provider rejected for context overflow — pruning "
               "tool payloads and retrying once");
        // Stay in the same object; ask the dispatch loop to re-arm the
        // BuildingBody phase with the trimmed messages.
        req.phase = InflightPhase::BuildingBody;
      return false;
      }
      req.phase = InflightPhase::Done;
      req.finalContent = makeErrorEnvelope("HTTP error: " + std::to_string(code));
      return false;
    }

    // 200 OK — if this attempt streamed over SSE, fold the adapter's
    // trailing frame and synthesize the non-streaming-shaped body so the
    // ParsingReply path is byte-identical either way. On shape rejection
    // (the "stream:true didn't actually stream" case, §5d of the streaming
    // spec) retry ONCE in plain mode; after that this request stays plain
    // (sseFallbackDone), because the sync path's per-iteration re-stream
    // only re-pays a known-bad endpoint.
    if (req.streamRequest) {
      SseState* s = req.sseState;
      const bool sseEngaged = s && s->adapter;
      if (sseEngaged) {
        for (const auto& e : s->adapter->finish()) foldSseEvent(*s, e);
        char* ct = nullptr;
        curl_easy_getinfo(req.easy, CURLINFO_CONTENT_TYPE, &ct);
        const bool usable = !s->hardFail &&
                            s->adapter->accepts((int)code, ct ? ct : "");
        if (usable) {
          req.responseBody = synthesizeNonStreamingBody(*s);
        } else if (!req.sseFallbackDone) {
          Logger::log("[sse] async stream attempt unusable (req=" +
                          std::to_string(req.reqId) + " http=" +
                          std::to_string(code) + ") — non-streaming retry",
                      Logger::WARN, "llama_client");
          req.streamRequest = false;
          req.sseFallbackDone = true;
          req.phase = InflightPhase::BuildingBody;  // re-arms plain attempt
          return false;  // BuildingBody kick re-arms + re-adds to multi
        } else {
          Logger::log("[sse] async stream unusable AGAIN (req=" +
                          std::to_string(req.reqId) + ") — accepting plain body",
                      Logger::WARN, "llama_client");
          req.streamRequest = false;
        }
      }
    }
    // 200 OK — record rate-limiter usage, then parse the envelope.
    {
      Json::Value root;
      if (parseJsonObject(req.responseBody, root)) {
        // The anchor + session + model record the MEASURED baseline for
        // the next turn's compaction floor (2026-10-31).
        noteUsage_(root, req.promptAnchorRowId, req.sessionIdSnap,
                   req.cfgSnap.model);
      }
    }
    req.phase = InflightPhase::ParsingReply;
    // Fall through to ParsingReply in this same call (no HTTP flight needed).
    // Recurse once so ParsingReply runs in-stride; the dispatch loop sees the
    // final phase + return on one stride rather than paying an extra poll.
    return stepInflight(req);
  }

  // ============================================================
  // ParsingReply — interpret the just-completed HTTP body.
  // ============================================================

    // === Salvage pruning for ContextExceeded (deepseek-harness style): ====
    // A provider-side 400 "context/error length exceeded" becomes a single
    // EXTRA attempt with pruned history — deterministic tool-result pruning
    // prunes the bulkiest payloads first (no LLM call: a recovery should
    // never block on the model when the model just screamed ITS own budget).
    // Rebuilds `msgs` in place (system[0] + history[1..n-2] + tail) and
    // always DOES prune some bytes before returning true. Guaranteed once
    // per request by the caller's salvagedOnce flag.
  case InflightPhase::ParsingReply: {
    Json::Value root;
    if (!parseJsonObject(req.responseBody, root)) {
      // Outer envelope (OpenAI/NIM shape) didn't parse as an OBJECT —
      // treat as malformed content → NudgePending.
      req.content = "";  // nothing extractable
      req.phase = InflightPhase::NudgePending;
      return stepInflight(req);
    }
    if (!root.isMember("choices") || root["choices"].empty()) {
      req.content = makeErrorEnvelope("Error: empty choices in response");
      req.phase = InflightPhase::Done;
      return false;
    }
    Json::Value message = root["choices"][0]["message"];
    std::string contentStr = message.get("content", "").asString();

    // Auto-continue on token-limit clipping (finish_reason=="length"):
    // the reply was cut mid-flight, possibly mid-envelope. Echo the RAW
    // partial back as the assistant message + a "continue exactly where
    // you stopped" nudge, re-arm, and concatenate the next slice onto
    // `continuationParts` — the joined text is envelope-validated as a
    // whole once the model actually finishes. Bounded: 3 continuations.
    {
      const Json::Value fr =
          root["choices"][0].get("finish_reason", Json::Value());
      const std::string finishReason =
          fr.isString() ? fr.asString() : std::string();
      // No-terminal = the stream was cut before [DONE]: the envelope may
      // parse but be incomplete (live incident 2026-09-28: a truncated
      // envelope parsed clean and ended the turn mid-reply). Same continue
      // path as finish_reason=length.
      const bool cutWithoutDone =
          req.streamRequest && req.sseState && !req.sseState->gotDone;
      if ((finishReason == "length" || cutWithoutDone) &&
          req.continuationCount < 3) {
        ++req.continuationCount;
        req.continuationParts += contentStr;
        Logger::log("[length-continue] req=" + std::to_string(req.reqId) +
                        " clipped at token limit (pass "
                        + std::to_string(req.continuationCount) +
                        "); continuing in-turn",
                    Logger::INFO, "llama_client");
        Json::Value echo;
        echo["role"] = "assistant";
        echo["content"] = contentStr;  // raw partial, cut and all
        req.messages.append(echo);
        req.msgRowIds.push_back(0);  // the echo is not a durable row
        Json::Value nudge;
        nudge["role"] = "user";
        nudge["content"] =
            "Your previous reply was cut off at the token limit "
            "(finish_reason=length). Continue EXACTLY where you stopped — "
            "same output format, no preamble, no repetition of text you "
            "already wrote. Complete the response.";
        req.messages.append(nudge);
        req.msgRowIds.push_back(0);  // the nudge is not a durable row
        // THE CONTINUATION'S EVENTS (Phase 3): the clipped reply and the
        // nudge that continues it — the in-turn exchanges live in the log
        // too (the migrated request reads the surface ✓).
        {
          Json::Value a;
          a["turn"] = Json::Int64(req.turnId);
          a["step"] = Json::Int64(req.iteration + 1);
          a["role"] = "assistant";
          a["message"]["content"] = contentStr;
          appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
          Json::Value u;
          u["role"] = "user";
          u["message"]["content"] = nudge["content"];
          appendEvent(req.sessionIdSnap, "user/message", surfacePayload(u));
        }
        // THE COMPACTION GATE: the continuation is a request like any
        // other — the check runs before it (this path re-arms inline, so
        // it does not pass through the BuildingBody seam).
        compactIfNeeded(req);
        // INLINE re-arm (the parking fix, 2026-09-28 live incident 17:37:
        // `BuildingBody + return false` strands the request — the kick
        // only runs at the top of the next dispatch iteration and block 6
        // has no deadline for an empty multi, so the turn sat 17+ minutes
        // after the continue nudge). Mirror the AwaitingRetryBackoff exit:
        // build the attempt HERE, hand the easy back to multi.
        Provider p2 = req.perRequestRotator->currentProvider();
        buildAndStartAttempt(req, p2);
        req.phase = InflightPhase::InflightHTTP;
        return true;  // caller re-adds to multi immediately
      }
      // Budget-exhausted cut (plan A.3, 2026-10-19): the 4th length cut
      // with no continuations left. Surface the TRUE cause honestly —
      // Info row + WARN log — then fall through to the join below so the
      // cut text still ships as the reply (cut text is REAL content, never
      // replaced by an error envelope; the message warns it may be
      // incomplete).
      if (nexus::lengthCutExhausted(finishReason, cutWithoutDone,
                                    req.continuationCount)) {
        const std::string msg =
            nexus::lengthCutExhaustedMessage(req.continuationCount);
        Logger::log("[length-exhausted] req=" +
                        std::to_string(req.reqId) + " " + msg,
                    Logger::WARN, "llama_client");
        if (auto is = infoSinkSnapshot()) is(msg);
      }
      if (!req.continuationParts.empty()) {
        // Final slice after continuation(s): join before validation.
        contentStr = req.continuationParts + contentStr;
        req.continuationParts.clear();
      }
    }

    // DIAGNOSTIC: log the raw model output BEFORE any parsing. Mirrors
    // generate():1180-1193. The raw shape tells us whether the model honored
    // response_format or emitted prose.
    {
      std::string raw_snip = contentStr;
      if (raw_snip.size() > 300) raw_snip = raw_snip.substr(0, 300) + "...";
      bool starts_brace = !contentStr.empty() && contentStr.front() == '{';
      bool has_native_tc = message.isMember("tool_calls") &&
                           message["tool_calls"].isArray() &&
                           !message["tool_calls"].empty();
      Logger::log("[llm-raw] iter=" + std::to_string(req.iteration) +
                      " len=" + std::to_string(contentStr.size()) +
                      " starts_brace=" + (starts_brace ? "1" : "0") +
                      " native_tool_calls=" + (has_native_tc ? "1" : "0") +
                      " snip=\"" + raw_snip + "\"",
                  Logger::DEBUG, "llama_client");
    }

    // Try parsing contentStr as the strict envelope {messages, tool_calls}.
    // parseJsonObject enforces the OBJECT contract (a digit-leading reply
    // must never reach the member access below).
    //
    // NATIVE-MODE EXCLUSION (operator ruling 2026-10-20): when the request
    // shipped native tools, the manual envelope does NOT exist on this
    // transport — parsing or salvaging envelope-shaped content teaches
    // the model the leak "works" (the live diagnosis: the salvage path
    // caught envelope-as-text and dispatched the calls, positively
    // reinforcing the exact behavior we're trying to eliminate). In
    // native mode, envelope-shaped content goes to the NUDGE (which
    // teaches the tool-calling mechanism), never to the salvage.
    const bool nativeTransport =
        req.perRequestRotator->currentProvider().sendNativeTools &&
        req.tools.isArray() && !req.tools.empty();
    Json::Value envelope;
    bool envelopeParsed = false;
    if (!nativeTransport) {
      envelopeParsed = parseJsonObject(contentStr, envelope);
      if (!envelopeParsed && !contentStr.empty()) {
        // Salvage pass for unescaped-arguments emissions — mirrors generate()
        // (see that comment; observed live on stealth/ox-alpha, 2026-08-22).
        std::string repaired;
        if (nexus::repairUnescapedArguments(contentStr, repaired)) {
          Logger::log("[llm-repair] unescaped tool-call arguments string salvaged" +
                          std::string(" snip=\"") +
                          (repaired.size() > 200 ? repaired.substr(0, 200) + "...\""
                                                 : repaired + "\""),
                      Logger::WARN, "llama_client");
          contentStr = repaired;
          envelopeParsed = parseJsonObject(contentStr, envelope);
        }
      }
    }

    // Tool-call path: non-empty tool_calls (either inside the envelope or as
    // native message.tool_calls). Mirrors generate():1211-1240.
    Json::Value toolCallsArray;
    if (envelopeParsed && envelope.isMember("tool_calls") &&
        envelope["tool_calls"].isArray() && !envelope["tool_calls"].empty()) {
      toolCallsArray = envelope["tool_calls"];
      Logger::log("[llm-branch] iter=" + std::to_string(req.iteration) +
                      " tool-turn/envelope N=" +
                      std::to_string(toolCallsArray.size()),
                  Logger::DEBUG, "llama_client");
    } else if (message.isMember("tool_calls") && message["tool_calls"].isArray() &&
               !message["tool_calls"].empty()) {
      Logger::log("[llm-branch] iter=" + std::to_string(req.iteration) +
                      " tool-turn/native-tc N=" +
                      std::to_string(message["tool_calls"].size()) +
                      " (provider routed tool_calls outside content) ",
                  Logger::DEBUG, "llama_client");
      toolCallsArray = Json::Value(Json::arrayValue);
      for (const auto& tc : message["tool_calls"]) {
        Json::Value e;
        e["id"] = tc.get("id", "");
        e["name"] = tc.get("function", Json::Value()).get("name", "");
        e["arguments"] = tc.get("function", Json::Value()).get("arguments", "");
        toolCallsArray.append(e);
      }
      // Build a synthetic envelope string for the assistant echo so history
      // looks like the model emitted the envelope even if it didn't.
      Json::Value synth;
      synth["messages"] = Json::Value(Json::arrayValue);
      synth["tool_calls"] = toolCallsArray;
      contentStr = Json::writeString(writerBuilder, synth);
    } else {
      // ----- Final-reply branch ----------------------------------------
      // (Mirrors generate():1241-1537.) No tool calls — final reply or
      // prose/empty. The helper isValidEnvelope decides whether we forward
      // or nudge.
      Logger::log("[llm-branch] iter=" + std::to_string(req.iteration) +
                      " final-turn envelope_parsed=" +
                      (envelopeParsed ? "1" : "0") +
                      " has_messages=" +
                      (envelopeParsed && envelope.isMember("messages") &&
                       envelope["messages"].isArray()
                           ? (envelope["messages"].empty() ? "empty"
                                                            : "nonempty")
                           : "absent") +
                      " has_tool_calls=" +
                      (envelopeParsed && envelope.isMember("tool_calls") &&
                       envelope["tool_calls"].isArray()
                           ? (envelope["tool_calls"].empty() ? "empty"
                                                              : "nonempty")
                           : "absent"),
                  Logger::DEBUG, "llama_client");

      req.content = contentStr;
      // Save the ORIGINAL model output BEFORE any nudge; used by the synth
      // fallback WARN to correlate pre/post-nudge output. Mirrors
      // generate():1281 (only on first final-reply attempt).
      if (!req.nudged) {
        req.firstTurnRaw = contentStr;
      }

      // NATIVE mode: the serving attempt shipped tools + tool_choice and
      // suppressed the envelope response_format — prose IS the final reply.
      // Wrap into the internal envelope (shared helper) and ship; the
      // manual validation/nudge machinery never runs. THE GUARD: envelope-
      // shaped content is a tool-call retry-intent (the manual-envelope
      // habit leaking as prose), never an answer — it falls to the manual
      // machinery (salvage → nudge) instead. THE STRUCTURAL GATE
      // (2026-10-24, "no hacks" ruling): on the native transport the
      /// reply channel is PROSE — a final reply NEVER OPENS WITH '{'
      /// (opensWithBrace). Any brace-rooted content is a tool-call
      /// emission in some dialect, complete or truncated. The nudge
      /// loop below teaches the native mechanism; a model that means to
      /// hand the user JSON fences it in markdown, per the contract.
      const bool nativeFinal =
          req.perRequestRotator->currentProvider().sendNativeTools &&
          req.tools.isArray() && !req.tools.empty() && !contentStr.empty() &&
          !opensWithBrace(contentStr);
      if (nativeFinal) {
        Logger::log("[llm-branch] native final reply (prose, len=" +
                        std::to_string(contentStr.size()) + ")",
                    Logger::DEBUG, "llama_client");
        req.content = proseAsEnvelope(contentStr);
        keyRotator_.advanceForNextRequest();
        Logger::log("[rr] prompt succeeded — advancing to provider index " +
                        std::to_string(keyRotator_.currentIndex()),
                    Logger::INFO, "llama_client");
        // Steer-at-turn-close parity with the manual branch below.
        if (steerPending() > 0) {
          Json::Value echo;
          echo["role"] = "assistant";
          echo["content"] = req.content;
          req.messages.append(echo);
          req.msgRowIds.push_back(0);  // the echo is not a durable row
          const int n = drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);
          if (n > 0) {
            req.phase = InflightPhase::BuildingBody;
            return false;
          }
        }
        req.phase = InflightPhase::Done;
        req.finalContent = req.content;
        return false;
      }

      // NATIVE-MODE: isValidEnvelope validates against the MANUAL envelope
      // schema — a leaked envelope IS a valid envelope, so it would pass and
      // close the turn with the leak as the reply. In native mode the ONLY
      // valid final is nativeFinal (clean prose); envelope-shaped content
      // goes to the nudge, NEVER to the isValidEnvelope path (the live
      // 12:21:13 premature close: leak #3, no nudge, [rr] advancing, tool
      // calls lost — the agent's own forensics).
      if (!nativeTransport && isValidEnvelope(req.content)) {
        // Round-robin across prompts (qt-irc contract): this prompt
        // SUCCEEDED — the next one starts on the next provider.
        keyRotator_.advanceForNextRequest();
        Logger::log("[rr] prompt succeeded — advancing to provider index " +
                        std::to_string(keyRotator_.currentIndex()),
                    Logger::INFO, "llama_client");
        // Steer-at-turn-close: a Ctrl+S that arrived while the FINAL request
        // was in flight must NOT strand the text until the next turn (kimi
        // holds the turn open instead). Echo the just-finished reply into
        // messages + persist the steers, then keep going.
        if (steerPending() > 0) {
          Json::Value echo;
          echo["role"] = "assistant";
          echo["content"] = req.content;  // the envelope the model just sent
          req.messages.append(echo);
          req.msgRowIds.push_back(0);  // the echo is not a durable row
          const int n = drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);
          if (n > 0) {
            req.phase = InflightPhase::BuildingBody;
            return false;  // BuildingBody kick re-arms a fresh attempt
          }
        }
        // Clean envelope — ship it.
        req.phase = InflightPhase::Done;
        req.finalContent = req.content;
        return false;
      }
      // Malformed → NudgePending (which may synth-fallback if exhausted).
      req.phase = InflightPhase::NudgePending;
      return stepInflight(req);
    }

    // Tool-call branch: stash parsed toolCallsArray + contentStr for the
    // ToolCallPending phase to consume.
    req.content = contentStr;
    // THE NUDGE STREAK RESETS ON RECOVERY (2026-11-15). The nudge budget
    // measures CONSECUTIVE malformed replies, not the turn total: a model
    // that recovers by emitting a proper native `message.tool_calls` has
    // broken the streak, so the next slip starts a fresh budget. Without
    // the reset an early slip kept counting for the whole request and the
    // turn could still abort with "turn aborted after the nudge budget"
    // long after the model had learned the mechanism.
    req.nudgeCount = 0;
    // Carry toolCallsArray through phase transition via a member. We use a
    // JSON-serialized form stashed in a transient field — but the simpler
    // approach is to re-parse from req.content in ToolCallPending (the
    // envelope with tool_calls is in req.content). Avoids extra member.
    req.phase = InflightPhase::ToolCallPending;
    return stepInflight(req);
  }

  // ============================================================
  // ToolCallPending — execute tool_calls[] from the last reply.
  // ============================================================
  case InflightPhase::ToolCallPending: {
    // Reparse the envelope from req.content to recover tool_calls[] +
    // the synthetic envelope string for the assistant echo. (See comment
    // in ParsingReply for why we don't carry toolCallsArray as a member.)
    Json::Value envelope;
    if (!parseJsonObject(req.content, envelope) ||
        !envelope.isMember("tool_calls") || !envelope["tool_calls"].isArray()) {
      // Shouldn't happen — we came here from ParsingReply's tool branch
      // which already validated envelope shape. Treat as a final-reply
      // Done with the content we have.
      req.phase = InflightPhase::Done;
      req.finalContent = req.content;
      return false;
    }
    const Json::Value& toolCallsArray = envelope["tool_calls"];

    // Bounded by MAX_TOOL_ITERATIONS (generate():899).
    const int MAX_TOOL_ITERATIONS = 64;
    req.iteration++;
    if (req.iteration > MAX_TOOL_ITERATIONS) {
      req.phase = InflightPhase::Done;
      req.finalContent = makeErrorEnvelope(
          "Error: tool-call loop exhausted maximum iterations (" +
          std::to_string(MAX_TOOL_ITERATIONS) + ")");
      return false;
    }

    // Pre-tool-call feedback (2026-09-28, revised 2026-09-29): emit for
    // ALL tool-turn envelopes — the UI's ReplyChunk handler OVERWRITES the
    // live-stream row when liveConsumed=false (one display, positioned
    // above the tool rows), and appends when the live row is already
    // consumed. The overwrite is the dedupe: emit + live stream are the
    // same row, never two. The raw envelope echo below persists the
    // text — no extra DB row.
    if (true) {
      if (envelope.isMember("messages") && envelope["messages"].isArray()) {
        for (const auto& m : envelope["messages"]) {
          const std::string text =
              m.isObject() && m.isMember("message") && m["message"].isString()
                  ? m["message"].asString()
                  : std::string();
          if (!text.empty() &&
              text.find_first_not_of(" \t\r\n") != std::string::npos) {
            if (auto rs = replySinkSnapshot()) rs(text);
          }
        }
      }
    }

    // Execute the round's tool calls (P3: two-pass with subagent
    // GROUPING). Pass 1: structural-parse every entry up front. Pass 2a:
    // non-subagent calls execute sequentially IN ENVELOPE ORDER (spec's
    // pinned rule); pass 2b: >= 2 subagent calls run as ONE
    // SubagentRunner::runParallel wave (results merged per call id,
    // appended after the sequential results); exactly 1 subagent call
    // keeps the per-call plugin path (spec parity).
    struct ParsedEntry {
      Json::ArrayIndex idx;
      bool ok;
      nexus::ParsedToolCall call;
      std::string err;
    };
    std::vector<ParsedEntry> entries;
    for (Json::ArrayIndex i = 0; i < toolCallsArray.size(); ++i) {
      ParsedEntry e;
      e.idx = i;
      nexus::ParsedToolCall call;
      e.ok = nexus::parseToolCallEntry(toolCallsArray[i], call, e.err) == 1;
      if (e.ok) e.call = std::move(call);
      entries.push_back(std::move(e));
    }

    // Lambda: the per-call execution body shared by sequential + single
    // paths (toolSink gutter events, the callable gate, executeTool).
    auto runOneCall = [&](nexus::ParsedToolCall& call,
                          const std::string& callErr,
                          Json::ArrayIndex /*order Unused*/) {
      std::string tool_name, tool_id, tool_result;
      if (callErr.empty() == false) {
        Logger::log("Malformed tool_call[" + std::to_string(callErr.size()) +
                        "] context",
                    Logger::DEBUG, "llama");
      }
      if (!callErr.empty()) {
        tool_name = "(unparsed)";
        tool_result = "Error: malformed tool call rejected: " + callErr +
                      ". Re-emit the tool_calls entry as "
                      "{\"id\":\"call_1\",\"name\":\"<tool>\","
                      "\"arguments\":\"{...}\"}";
      } else {
        tool_name = call.name;
        tool_id = call.id;
        auto toolSink = toolEventSinkSnapshot();
        if (toolSink) {
          Json::StreamWriterBuilder wb;
          wb["indentation"] = "";
          std::string preview = call.args.isNull()
                                    ? std::string()
                                    : Json::writeString(wb, call.args);
          if (preview.size() > 65536) preview = preview.substr(0, 65536);
          toolSink({/*start=*/true, tool_name, preview, "", 0, 0, false});
        }
        const bool toolCallable = toolManager_->getTool(tool_name) != nullptr ||
                                  toolManager_->isToolLoaded(tool_name);
        if (!toolCallable) {
          tool_result = "Error: Unknown tool: " + tool_name;
        } else {
          tool_result = toolManager_->executeTool(tool_name, call.args);
        }
        if (toolSink) {
          constexpr std::size_t kPreviewCap = 8192;
          // JSON-valid bounding (see boundedResultPreview): the UI
          // re-parses the envelope — a mid-JSON byte cap degrades the
          // result row to a raw dump.
          std::string prev = boundedResultPreview(tool_result, kPreviewCap);
          int droppedLines = 0;
          if (tool_result.size() > prev.size()) {
            for (std::size_t ci = prev.size(); ci < tool_result.size(); ++ci)
              if (tool_result[ci] == '\n') ++droppedLines;
          }
          const bool isErr = tool_result.rfind("Error:", 0) == 0 ||
                             tool_result.rfind("Error", 0) == 0;
          toolSink({/*start=*/false, tool_name, "", prev,
                    tool_result.size(), droppedLines, isErr,
                    backgroundJobIdOf(tool_result)});
        }
      }
      return std::make_pair(tool_name + (tool_id.empty() ? "" :
                    " (id=" + tool_id + ")"), tool_result);
    };

    Json::Value resultsMsg;
    resultsMsg["role"] = "user";
    std::string resultsBody;

    // THE ROUND'S EVENTS (Phase 2/3): the assistant's reply — its content
    // is a BLOCK ARRAY (the text + one tool-call block per call ✓, the
    // native pairing ✓) — and one tool/call per requested call (log-only
    // — the model's raw request).
    {
      Json::Value a;
      a["turn"] = Json::Int64(req.turnId);
      a["step"] = Json::Int64(req.iteration + 1);
      a["role"] = "assistant";
      Json::Value blocks(Json::arrayValue);
      Json::Value textBlock;
      textBlock["type"] = "text";
      textBlock["text"] = extractReadableAssistantText(req.content);
      blocks.append(textBlock);
      for (const auto& e : entries) {
        // The NATIVE tool-call shape (the provider's ✓): the projection
        // passes it through to the request unchanged ✓.
        Json::Value call;
        call["id"] = e.call.id;
        call["type"] = "function";
        Json::StreamWriterBuilder aw;
        aw["indentation"] = "";
        call["function"]["name"] = e.call.name;
        call["function"]["arguments"] =
            e.call.args.isObject() ? Json::writeString(aw, e.call.args) : "";
        Json::Value block;
        block["toolCall"] = call;
        blocks.append(block);
      }
      a["message"]["content"] = blocks;
      req.roundAssistantSeq =
          appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
      for (const auto& e : entries) {
        Json::Value c;
        c["turn"] = Json::Int64(req.turnId);
        c["step"] = Json::Int64(req.iteration + 1);
        c["callId"] = e.call.id;
        c["name"] = e.call.name;
        Json::StreamWriterBuilder aw;
        aw["indentation"] = "";
        c["arguments"] =
            e.call.args.isObject() ? Json::writeString(aw, e.call.args) : "";
        appendEvent(req.sessionIdSnap, "tool/call", writeEventJson(c));
      }
    }

    // The tool/result event for ONE call (the pairing ✓): the result
    // rides with the call id the assistant used ✓.
    auto appendToolResult = [&](const std::string& callId,
                                const std::string& name,
                                const std::string& result) {
      Json::Value r;
      r["turn"] = Json::Int64(req.turnId);
      r["step"] = Json::Int64(req.iteration + 1);
      r["message"]["role"] = "tool";
      r["message"]["toolCallId"] = callId;
      r["message"]["name"] = name;
      r["message"]["content"] = result;
      req.roundResultsSeq =
          appendEvent(req.sessionIdSnap, "tool/result", surfacePayload(r));
    };

    // Pass 2a: sequential (non-subagent) calls, envelope order.
    std::vector<ParsedEntry*> subagentEntries;
    for (auto& e : entries) {
      const bool isSubagent =
          e.ok && e.call.name == "subagent" && !e.call.name.empty();
      if (isSubagent) {
        subagentEntries.push_back(&e);
        continue;
      }
      const std::string callErr = e.ok ? std::string() : e.err;
      std::string label, tool_result;
      if (!e.ok) {
        // M4: malformed entries emit "(unparsed)" start/end gutter rows
        // (the old loop emitted none) — an intentional, flagged UI parity
        // change: a rejected call deserves a visible tombstone, not a
        // silent drop.
        // Preserve the malformed-entry diagnostics of the old loop.
        label = "(unparsed)";
        tool_result = "Error: malformed tool call rejected: " + e.err +
                      ". Re-emit the tool_calls entry as "
                      "{\"id\":\"call_1\",\"name\":\"<tool>\","
                      "\"arguments\":\"{...}\"}";
        auto toolSink = toolEventSinkSnapshot();
        if (toolSink)
          toolSink({true, label, "", "", 0, 0, false});
        if (toolSink)
          toolSink({false, label, "", tool_result, tool_result.size(), 0, true});
      } else {
        std::tie(label, tool_result) = runOneCall(e.call, std::string(), e.idx);
      }
      appendToolResult(e.call.id, e.call.name, tool_result);
      if (!resultsBody.empty()) resultsBody += "\n";
      resultsBody += "Tool result for " + label + ": " + tool_result;
    }

    // Pass 2b: the subagent wave.
    if (!subagentEntries.empty()) {
      // I2: the grouped path bypasses the per-call callable gate — apply
      // the SAME manifest gate here: a hallucinated subagent call (the
      // tool curated out of the surface) must NOT spawn children.
      const bool subagentCallable =
          subagentRunner_ != nullptr &&
          (toolManager_->getTool("subagent") != nullptr ||
           toolManager_->isToolLoaded("subagent"));
      if (subagentEntries.size() >= 2 && subagentCallable) {
        std::vector<nexus::SubagentRunner::ChildRequest> children;
        for (auto* e : subagentEntries) {
          nexus::SubagentRunner::ChildRequest cr;
          cr.callId = e->call.id;
          // I2: argument validation parity with the plugin (its
          // instructive rejection beats the runner's opaque begin
          // failure). Non-string/missing fields reject per entry.
          const Json::Value& d = e->call.args.isObject()
                                     ? e->call.args : Json::Value(Json::objectValue);
          if (!d.get("description", "").isString() ||
              d.get("description", "").asString().empty() ||
              !d.get("prompt", "").isString() ||
              d.get("prompt", "").asString().empty()) {
            cr.prompt.clear();  // flag: rejected below per entry
            cr.description = d.get("description", "").isString()
                                 ? d.get("description", "").asString()
                                 : std::string();
          } else {
            cr.description = d.get("description", "").asString();
            cr.prompt = d.get("prompt", "").asString();
            cr.model = d.get("model", "").isString()
                           ? d.get("model", "").asString()
                           : std::string();
            cr.background = d.get("background", false).isBool() &&
                            d.get("background", false).asBool();
          }
          children.push_back(std::move(cr));
        }
        auto toolSink = toolEventSinkSnapshot();
        for (const auto& cr : children)
          if (toolSink) toolSink({true, "subagent",
                                  cr.description, "", 0, 0, false});
        std::map<std::string, std::string> byId;
        std::vector<nexus::SubagentRunner::ChildRequest> dispatch;
        std::vector<nexus::SubagentRunner::ChildRequest> background;
        for (auto& cr : children) {
          if (cr.prompt.empty()) {
            byId[cr.callId] =
                "Error: subagent requires non-empty 'description' and "
                "'prompt' parameters";
          } else if (cr.background) {
            // BACKGROUND spawn (the 2026-10-26 plan, Task 2/3): the child
            // is registered and driven by the registry's pump — the tool
            // result returns IMMEDIATELY and the child settles later as a
            // notice (the parent's turn closes meanwhile).
            background.push_back(cr);
          } else {
            dispatch.push_back(cr);
          }
        }
        if (!dispatch.empty()) {
          auto waveResults =
              subagentRunner_->runParallel(dispatch, cancelRequested_);
          for (auto& wr : waveResults) byId[wr.callId] = wr.body;
        }
        if (!background.empty()) {
          std::string bgErr;
          const std::string launch =
              subagentRunner_->runBackground(background, bgErr);
          const std::string body = launch.empty()
                                       ? ("Error: background subagent refused: " +
                                          bgErr)
                                       : launch;
          for (auto& cr : background) byId[cr.callId] = body;
        }
        for (auto* e : subagentEntries) {
          const std::string body = byId.count(e->call.id)
                                       ? byId[e->call.id]
                                       : "Error: missing subagent result";
          const std::string label =
              "subagent" + (e->call.id.empty() ? "" : " (id=" +
                                                       e->call.id + ")");
          if (!resultsBody.empty()) resultsBody += "\n";
          resultsBody += "Tool result for " + label + ": " + body;
          if (toolSink)
            toolSink({false, "subagent", "", body,
                      body.size(), 0,
                      body.rfind("Error", 0) == 0});
        }
      } else {
        // 0/1 call or no runner wired: per-call plugin path (parity).
        for (auto* e : subagentEntries) {
          std::string label, tool_result;
          std::tie(label, tool_result) =
              runOneCall(e->call, e->ok ? std::string() : e->err, e->idx);
          appendToolResult(e->call.id, "subagent", tool_result);
          if (!resultsBody.empty()) resultsBody += "\n";
          resultsBody += "Tool result for " + label + ": " + tool_result;
        }
      }
    }

    // Append assistant echo (the raw envelope JSON string the model emitted)
    // + the user tool-results message. Mirrors generate():1579-1591.
    //
    // === body-size safety cap (bad_alloc defense, see task #104) ============
    // A pathological tool-call loop can grow req.messages unboundedly: each
    // iteration appends (a) the raw envelope JSON the model emitted (which
    // may itself include a tool_calls array with multi-KB arguments) and
    // (b) the tool results message (which echoes those args + adds the tool
    // output). Across MAX_TOOL_ITERATIONS=64 iterations the body can reach
    // ~hundreds of KB (observed 413213 bytes post-mortem in the 2026-08-08
    // smoke; prior 2026-08-07 log showed 30946→422207 over iter=14+). With
    // kMaxInflight=4 four such requests overlapping can heap-fragment until
    // a `std::bad_alloc` escapes processAsyncBatch and kills the inference
    // thread (the caller's trampoline catches + exits cleanly).
    //
    // We measure the candidate body AFTER appending; if it exceeds the cap
    // we DON'T attempt the next HTTP flight — instead synthesize a final
    // envelope telling the operator the loop was capped. The messages
    // array stays at its pre-append size on the cap branch so we don't
    // leak a giant assistant echo past the abort.
    //
    // (Duplicate-text fix, 2026-09-28: this block used to re-emit
    // messages[].message a SECOND time — unconditionally, after tool
    // execution — so tool-turn envelope text double-painted (non-streamed
    // turns: twice via the reply sink; streamed turns: once more on top of
    // the live SSE TextChunks that already painted it). The pre-tool emit
    // above is the SINGLE paint path now — gated !streamRequest — and the
    // raw envelope echo below still persists the text for the model's own
    // history, so nothing is lost.)

    Json::Value priorAssistant;
    priorAssistant["role"] = "assistant";
    priorAssistant["content"] = req.content;
    req.messages.append(priorAssistant);
    req.msgRowIds.push_back(0);  // the durable id lands after the persist

    resultsMsg["content"] =
        "Tool results:\n" + resultsBody +
        "\nPlease use these results to answer the user.";
    req.messages.append(resultsMsg);
    req.msgRowIds.push_back(0);

    // REAL-TIME durability (2026-10-13's interrupt memory hole): the
    // completed tool round is durable the moment it lands — the LOG's
    // events carry it ✓ (the assistant/message + one tool/result per call
    // ✓ — the native pairing ✓). The legacy conversation_history rows are
    // no longer written ✓ (the table stays the backfill's source ✓).
    //
    // The in-memory messages name the round's events: the id mapping stays
    // index-aligned with `messages` ✓.
    {
      const std::size_t n = req.msgRowIds.size();
      if (n >= 2) {
        req.msgRowIds[n - 2] = req.roundAssistantSeq;
        req.msgRowIds[n - 1] = req.roundResultsSeq;
      }
      // The anchor follows the newest durable event (see the first build).
      if (req.roundAssistantSeq > 0) req.promptAnchorRowId = req.roundAssistantSeq;
      if (req.roundResultsSeq > 0) req.promptAnchorRowId = req.roundResultsSeq;
    }

    // THE COMPACTION GATE — before EVERY request that ships a prompt
    // (opencode's shape): the tool round is a request like any other, and
    // a long tool round used to run the context past the window with the
    // trigger still unevaluated (the gate only ran in the turn's first
    // message assembly).
    compactIfNeeded(req);

    // Steer step-boundary: Ctrl+S that arrived during tool execution lands
    // HERE — after the tool-batch results are in `messages`, before the next
    // HTTP attempt is built. (kimi-code's drain-at-step boundary.)
    drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);

    // Estimate serialized size cheaply via Json::writeString on a throwaway
    // writer. NB: this is O(body-size) per iteration but the loop is bounded
    // to MAX_TOOL_ITERATIONS and ToolCallPending only fires per iter, so the
    // cost is <= 64 × cap_size — negligible vs the curl wait it gates.
    //
    // Cap raised 2026-08-10 from 200 KB → 2 MB after a real-world failure:
    // the operator's `get_conversation_history limit=500` produced a ~500 KB
    // tool result in a single iteration, immediately tripping the 200 KB
    // ceiling and synthesizing
    //   "Error: tool-call loop body-size cap exceeded (504212 > 204800);
    //    too much tool I/O for one turn"
    // before the model ever saw the rows it asked for. The 200 KB cap was
    // sized for the historical worst case (2026-08-08 smoke: 413 KB across
    // iter=14+ with mid-KB tool args — well under 200 KB per single iter).
    // Modern legitimate tool I/O — DB reads with high limits, large file
    // reads via read_file — easily exceeds 200 KB in a single call. The 2 MB
    // ceiling admits a single ~500 KB DB dump plus several secondary tool
    // iterations (each ~100 KB typical) while still bounding pathological
    // runaway loops at 4 × 2 MB = 8 MB heap pressure under kMaxInflight=4,
    // comfortably within modern heap budgets. The MAX_TOOL_ITERATIONS=64
    // outer bound remains the primary runaway defense; the body-size cap
    // is the secondary bad_alloc guard.
    static constexpr size_t kMessagesBodyCap = 2 * 1024 * 1024;  // 2 MB
    {
      Json::StreamWriterBuilder capWriter;
      capWriter["indentation"] = "";
      std::string projected = Json::writeString(capWriter, req.messages);
      if (projected.size() > kMessagesBodyCap) {
        Logger::log("[stepInflight] ToolCallPending body-size cap exceeded: "
                    "messages serialized=" + std::to_string(projected.size()) +
                    " cap=" + std::to_string(kMessagesBodyCap) +
                    " iter=" + std::to_string(req.iteration) +
                    " session=" + req.sessionIdSnap,
                    Logger::WARN, "llama_client");
        req.phase = InflightPhase::Done;
        req.finalContent = makeErrorEnvelope(
            "Error: tool-call loop body-size cap exceeded (" +
            std::to_string(projected.size()) + " > " +
            std::to_string(kMessagesBodyCap) + "); too much tool I/O for one turn");
        return false;
      }
    }

    // Re-arm via BuildingBody (which skips setup since perRequestRotator +
    // messages are already populated). Fire fresh HTTP attempt on the same
    // provider — tool iterations don't rotate providers unless THIS attempt
    // 429s (handled in InflightHTTP).
    Provider p = req.perRequestRotator->currentProvider();
    buildAndStartAttempt(req, p);
    req.phase = InflightPhase::InflightHTTP;
    return true;  // caller adds to multi
  }

  // ============================================================
  // NudgePending — malformed envelope; nudge up to maxRetries=2.
  // ============================================================
  case InflightPhase::NudgePending: {
    const int maxRetries = 8; // native-mode leaks need more correction rounds (operator 2026-10-24: budget 8)
    if (req.nudgeCount >= maxRetries) {
      // Synth-fallback: wrap raw text in a minimal envelope + WARN log.
      // Mirrors generate():1460-1536. Uses req.firstTurnRaw for the first-turn
      // snippet so the WARN correlates pre-nudge vs post-nudge output.
      std::string rawForEnvelope = req.content;
      std::string snippet = req.content;
      if (snippet.size() > 200) snippet = snippet.substr(0, 200) + "...";
      for (char& ch : snippet) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
      }
      std::string first_snip = req.firstTurnRaw;
      if (first_snip.size() > 200) first_snip = first_snip.substr(0, 200) + "...";
      for (char& ch : first_snip) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
      }
      Logger::log("Schema violation: response_format not honored. model=" +
                      req.cfgSnap.model + " apiUrl=" + req.cfgSnap.apiUrl +
                      " first_turn_snippet=\"" + first_snip + "\"" +
                      " post_nudge_snippet=\"" + snippet + "\"" +
                      " nudge_retries=" + std::to_string(maxRetries),
                  Logger::WARN, "llama_client");

      if (rawForEnvelope.empty()) {
        rawForEnvelope = "(no response)";
      } else {
        /// NATIVE + brace-rooted exhaustion: the model repeatedly wrote
        /// its tool-call habit as text — any brace-rooted dialect
        /// (envelope, collapsed entry, bare arguments, truncated) — and
        /// never recovered. Shipping the raw garbage as the answer is
        /// worse than the honest error (the live 2026-10-17 report; the
        /// structural gate 2026-10-24 — one character rule, no
        /// key-guessing).
        if (req.perRequestRotator->currentProvider().sendNativeTools &&
            req.tools.isArray() && !req.tools.empty() &&
            opensWithBrace(rawForEnvelope)) {
          /// NEVER CLOSE ON AN UNCONSUMED STEER (the standing rule — the
          /// interrupt and clean-close sites all drain; this abort path
          /// dropped the steer instead, the live "steer never reached the
          /// model on aborted turns" symptom). Drain exactly like the
          /// sibling close sites: pending steers become the next user
          /// messages, the turn re-arms with a fresh nudge budget, and
          /// the model answers the steer next round.
          if (steerPending() > 0) {
            Json::Value echo;
            echo["role"] = "assistant";
            echo["content"] = req.content;  // what the model just sent
            req.messages.append(echo);
            req.msgRowIds.push_back(0);  // the echo is not a durable row
            const int n = drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);
            if (n > 0) {
              Logger::log("[async-abort] req=" + std::to_string(req.reqId) +
                              " kept open: drained " + std::to_string(n) +
                              " pending steer(s); re-arming",
                          Logger::INFO, "llama_client");
              req.phase = InflightPhase::BuildingBody;
              return false;
            }
          }
          req.finalContent = makeErrorEnvelope(
              "Error: the model repeatedly wrote tool calls as plain text "
              "instead of using the tool-calling mechanism; turn aborted "
              "after the nudge budget.");
          req.phase = InflightPhase::Done;
          return false;
        }
        // If content parses as the strict envelope, walk messages[] and
        // build the synthetic wrap from only non-empty entries.
        Json::Value ev;
        std::istringstream evs(rawForEnvelope);
        std::string everr;
        if (Json::parseFromStream(readerBuilder, evs, &ev, &everr) &&
            ev.isObject() && ev.isMember("messages") &&
            ev["messages"].isArray() && !ev["messages"].empty() &&
            ev.isMember("tool_calls") && ev["tool_calls"].isArray()) {
          std::string joined;
          bool first = true;
          for (const auto& m : ev["messages"]) {
            std::string piece = m.get("message", "").asString();
            if (piece.find_first_not_of(" \t\r\n") == std::string::npos) continue;
            if (!first) joined += "\n";
            joined += piece;
            first = false;
          }
          rawForEnvelope = joined.empty() ? "(no response)" : joined;
        }
      }
      Json::Value synth;
      synth["messages"] = Json::Value(Json::arrayValue);
      Json::Value m;
      m["message"] = rawForEnvelope;
      synth["messages"].append(m);
      synth["tool_calls"] = Json::Value(Json::arrayValue);
      req.finalContent = Json::writeString(writerBuilder, synth);
      req.phase = InflightPhase::Done;
      return false;
    }

    // Build the tailored nudge message. Mirrors generate():1366-1407.
    // Classify the trigger so the model gets a specific correction.
    std::string nudgeMsg;
    if (req.content.empty()) {
      nudgeMsg = "Your previous response was empty. Please provide a response.";
    } else {
      bool emptyMsgTrigger = [&]{
        Json::Value tv;
        std::istringstream tvs(req.content);
        std::string tverr;
        if (!Json::parseFromStream(readerBuilder, tvs, &tv, &tverr)) return false;
        if (!tv.isObject() || !tv.isMember("messages") ||
            !tv["messages"].isArray() || tv["messages"].empty() ||
            !tv.isMember("tool_calls") || !tv["tool_calls"].isArray()) {
          return false;
        }
        for (const auto& m : tv["messages"]) {
          if (!m.get("message", "").asString().empty()) return false;
        }
        return true;
      }();
      /// NATIVE-MODE EXCLUSION (the sync twin at the empty_msg branch;
      /// live 2026-10-22 13:38: the .content-dialect envelope classified
      /// empty_msg in a NATIVE session and this branch taught the manual
      /// envelope shape — re-seeding the habit the nudge exists to
      /// correct). The envelope does not exist on the native transport:
      /// empty_msg there is another tool-call retry-intent — the native
      /// nudge below teaches the native mechanism instead.
      const bool nativeTransport =
          req.perRequestRotator->currentProvider().sendNativeTools &&
          req.tools.isArray() && !req.tools.empty();
      if (emptyMsgTrigger && !nativeTransport) {
        Logger::log("[llm-nudge] msg=manual-empty-msg-teach", Logger::DEBUG,
                    "llama_client");
        nudgeMsg = "Your previous envelope parsed but every messages[].message "
                   "was an empty string. Reply ONLY with the strict JSON object "
                   "{\"messages\":[{\"message\":\"<your non-empty text>\"}],"
                   "\"tool_calls\":[]} where <your non-empty text> is the actual "
                   "answer to the user. Both arrays must be present; tool_calls is "
                   "empty when you are answering the user.";
      } else if (req.perRequestRotator->currentProvider().sendNativeTools &&
                 req.tools.isArray() && !req.tools.empty()) {
        // NATIVE transport: never teach the envelope — the shape doesn't
        // exist on this path and re-teaching it seeds the confusion.
        Logger::log("[llm-nudge] msg=native-mechanism", Logger::DEBUG,
                    "llama_client");
        nudgeMsg = nativeToolsNudge();
      } else {
        Logger::log("[llm-nudge] msg=manual-envelope-teach", Logger::DEBUG,
                    "llama_client");
        nudgeMsg = "Your previous response was not valid JSON matching the required "
                   "envelope. Reply ONLY with the strict JSON object "
                   "{\"messages\":[{\"message\":\"<your text>\"}],\"tool_calls\":[]} "
                   "and NOTHING else — no markdown fences, no commentary, no "
                   "preamble. Both arrays must be present; tool_calls is empty when "
                   "you are answering the user.";
      }
    }

    // DIAGNOSTIC: log the trigger. Mirrors generate():1330-1364.
    {
      std::string trig_snip = req.content;
      if (trig_snip.size() > 300) trig_snip = trig_snip.substr(0, 300) + "...";
      std::string trigger;
      if (req.content.empty()) {
        trigger = "empty";
      } else {
        Json::Value tv;
        std::istringstream tvs(req.content);
        std::string tverr;
        if (Json::parseFromStream(readerBuilder, tvs, &tv, &tverr) &&
            tv.isObject() && tv.isMember("messages") &&
            tv["messages"].isArray() && !tv["messages"].empty() &&
            tv.isMember("tool_calls") && tv["tool_calls"].isArray()) {
          trigger = "empty_msg";
        } else {
          trigger = "invalid";
        }
      }
      Logger::log("[llm-nudge] try=" + std::to_string(req.nudgeCount + 1) +
                      "/" + std::to_string(maxRetries) +
                      " trigger=" + trigger +
                      " prev_snip=\"" + trig_snip + "\"",
                  Logger::DEBUG, "llama_client");
    }

    // Append assistant echo + the nudge user turn. Mirrors generate():1409-1414.
    Json::Value priorAssistant;
    priorAssistant["role"] = "assistant";
    priorAssistant["content"] = req.content;
    req.messages.append(priorAssistant);
    req.msgRowIds.push_back(0);  // the echo is not a durable row
    Json::Value nudgeTurn;
    nudgeTurn["role"] = "user";
    nudgeTurn["content"] = nudgeMsg;
    req.messages.append(nudgeTurn);
    req.msgRowIds.push_back(0);  // the nudge is not a durable row
    // THE NUDGE'S EVENTS (Phase 3): the malformed reply and the nudge that
    // asks for a proper one — the in-turn exchanges live in the log too ✓.
    {
      Json::Value a;
      a["turn"] = Json::Int64(req.turnId);
      a["step"] = Json::Int64(req.iteration + 1);
      a["role"] = "assistant";
      a["message"]["content"] = req.content;
      appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
      Json::Value u;
      u["role"] = "user";
      u["message"]["content"] = nudgeMsg;
      appendEvent(req.sessionIdSnap, "user/message", surfacePayload(u));
    }

    req.nudgeCount++;
    req.nudged = true;

    // THE COMPACTION GATE: the nudge is a request like any other — it
    // ships the conversation, so the check runs before it (this path
    // re-arms inline and does not pass through the BuildingBody seam).
    compactIfNeeded(req);

    // Re-arm for the nudge HTTP. Same provider (nudge doesn't rotate).
    Provider p = req.perRequestRotator->currentProvider();
    buildAndStartAttempt(req, p);
    req.phase = InflightPhase::InflightHTTP;
    return true;  // caller adds to multi
  }

  // ============================================================
  // AwaitingRetryBackoff — dispatch loop saw retryReadyAt elapsed.
  // ============================================================
  case InflightPhase::AwaitingRetryBackoff: {
    // Called by the dispatch loop's Block 5 when retryReadyAt <= now. Re-arm
    // a fresh HTTP attempt on the new (rotated) provider. The pool may
    // still have providers to try; if it's truly exhausted AND the cooldown
    // elapsed, onRateLimited has already cycled through and the next
    // currentProvider() points back at index 0 with a fresh round ready.
    Provider p = req.perRequestRotator->currentProvider();
    buildAndStartAttempt(req, p);
    req.phase = InflightPhase::InflightHTTP;
    return true;  // caller adds to multi
  }

  case InflightPhase::Done:
    return false;
  }
  return false;  // unreachable; silences -Wreturn-type
}

// emitReplyAndLog — phase-Done completion handler. Parses the final envelope
// `finalContent`, dispatches each messages[].message to the caller's emit
// callback (a 200ms drip separates lines, matching the synchronous path's
// pacing), and persists user + assistant rows to ctxManager.
void LlamaClient::emitReplyAndLog(
    InflightRequest& req,
    std::function<void(const std::string& message)> emit) {
  if (req.finalContent.empty()) {
    Logger::log("Empty response for session=" + req.sessionIdSnap,
                Logger::DEBUG, "llama_client");
    return;
  }

  // Parse the envelope; send each messages[].message to the reply sink.
  // (The qt-irc-test 200ms drip between lines was IRC flood protection — a
  // TUI wants the reply immediately; removed 2026-09-16.)
  // If no sink is registered, skip the emit but still persist the row.
  Json::CharReaderBuilder reader;
  Json::Value root;
  std::string errs;
  std::istringstream iss(req.finalContent);
  if (Json::parseFromStream(reader, iss, &root, &errs) && root.isObject()) {
    if (root.isMember("messages") && root["messages"].isArray()) {
      for (const auto& item : root["messages"]) {
        if (!item.isMember("message")) continue;
        std::string msg = item["message"].asString();
        if (msg.empty()) continue;
        if (emit) {
          emit(msg);
        }
      }
    } else {
      Logger::log("Schema violation (ill-formed envelope): missing messages[]. "
                  "session=" + req.sessionIdSnap,
                  Logger::WARN, "llama_client");
      if (emit) {
        emit("(no valid response)");
      }
    }
  } else {
    Logger::log("Schema violation (unparseable envelope): session=" +
                    req.sessionIdSnap,
                Logger::WARN, "llama_client");
    if (emit) {
      emit("(no valid response)");
    }
  }

  // Persist the FINAL assistant row (REAL-TIME history, 2026-10-13): the
  // user prompt + every completed tool round now write when they happen
  // (turn start + the ToolCallPending fold), so this block writes ONLY
  // the final assistant message — and an operator cancel leaves history
  // complete: the rounds are durable, finalContent carries the
  // "(turn interrupted)" marker as the closing note.
  if (!req.skipLLMInternalLog && ctxManager_ && !req.sessionIdSnap.empty()) {
    // THE TURN'S LAST EVENTS (Phase 3): the assistant's final message (the
    // surface's assistant/message) and the turn/end. The log is the record
    // ✓ — the legacy conversation_history row is no longer written ✓.
    //
    // The content is the readable text (what the agent actually said ✓),
    // not the raw envelope JSON ✓.
    const std::string finalText = extractReadableAssistantText(req.finalContent);
    Json::Value a;
    a["turn"] = Json::Int64(req.turnId);
    a["step"] = Json::Int64(req.iteration + 1);
    a["role"] = "assistant";
    a["message"]["content"] = finalText;
    appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
    Json::Value e;
    e["turn"] = Json::Int64(req.turnId);
    e["reason"] = "complete";
    appendEvent(req.sessionIdSnap, "turn/end", writeEventJson(e));
  }
}


// === External-drive turn API (P3 parallel subagents) ========================
//
// One turn per instance, driven by the caller's thread (see the header
// contract). No mailbox admission anywhere on this path — the caller's
// thread-local mailbox is never read, drained, or doorbelled.

bool LlamaClient::beginTurn(const std::string& prompt) {
  if (turnActive()) return false;  // one active turn per instance
  if (prompt.empty()) return false;
  if (!externalMulti_) {
    externalMulti_ = curl_multi_init();
    if (!externalMulti_) return false;
  }
  PromptRequest req;
  req.kind = PromptRequest::Kind::Prompt;
  req.prompt = prompt;
  externalResult_.clear();
  // Null sinks: children stream nowhere (sync-path parity); the turn
  // completion is captured via the external flag at the Done sites.
  enqueueRequestImpl(req, externalMulti_, ControlSink(), TurnSink(),
                      /*external=*/true);
  return turnActive();
}

int LlamaClient::collectWaitFds(struct pollfd* out, int max) {
  if (!externalMulti_ || max <= 0) return 0;
  fd_set rd, wr, ex;
  FD_ZERO(&rd);
  FD_ZERO(&wr);
  FD_ZERO(&ex);
  int maxfd = -1;
  const CURLMcode rc =
      curl_multi_fdset(externalMulti_, &rd, &wr, &ex, &maxfd);
  if (rc != CURLM_OK || maxfd < 0) return 0;
  int n = 0;
  for (int fd = 0; fd <= maxfd && n < max; ++fd) {
    short events = 0;
    if (FD_ISSET(fd, &rd)) events |= POLLIN;
    if (FD_ISSET(fd, &wr)) events |= POLLOUT;
    if (events) {
      out[n].fd = fd;
      out[n].events = events;
      out[n].revents = 0;
      ++n;
    }
  }
  return n;
}

long long LlamaClient::nextDeadlineMs() {
  if (inflight_.empty() || !externalMulti_) return -1;
  const auto now = std::chrono::steady_clock::now();
  long long best = -1;
  for (const auto& r : inflight_) {
    if (r.phase == InflightPhase::AwaitingRetryBackoff &&
        r.retryReadyAt > now) {
      const long long ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              r.retryReadyAt - now)
              .count();
      if (best < 0 || ms < best) best = ms > 0 ? ms : 1;
    }
  }
  const long long sd = appdataStallDeadlineMs(inflight_);  // 0 = none
  if (sd > 0 && (best < 0 || sd < best)) best = sd;
  long curlMs = -1;
  if (curl_multi_timeout(externalMulti_, &curlMs) == CURLM_OK &&
      curlMs >= 0 && (best < 0 || curlMs < best))
    best = curlMs;
  return best;
}

bool LlamaClient::pumpActiveTurn() {
  if (!turnActive() || !externalMulti_) return false;
  ReplySink replySink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    replySink = replySink_;
  }
  // Null turnSink: no UI busy semantics for external children.
  handleAppdataExpiry(externalMulti_, replySink, TurnSink());
  pumpCore(externalMulti_, replySink, TurnSink());
  return turnActive();
}

bool LlamaClient::turnActive() const { return !inflight_.empty(); }

std::string LlamaClient::takeTurnResult() {
  std::string out = std::move(externalResult_);
  externalResult_.clear();
  return out;
}

} // namespace nexus

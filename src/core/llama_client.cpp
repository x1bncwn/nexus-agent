#include "llama_client.h"
// PromptRequest: the complete type (not just forward-declared) so the
// drain loops can stack-construct it and receiveTimeout<PromptRequest>
// resolves the template.
#include "prompt_request.h"
#include "build_request_body.h"
#include "tools/tool_manager.h"
#include "tools/subagent.h"
#include "tool_call_parse.h"
#include "job_notice.h"
#include "envelope_text.h"
#include "llama_envelope.h"
#include "response_schema.h"
#include "sse_state.h"
#include "length_cut.h"
#include "context_compaction.h"
#include "context_window.h"
#include "provider_pool.h"
#include "request_shape.h"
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

namespace nexus {

// The request-shape summary lives in core/request_shape.h (header-only).

static size_t WriteCallback(void* contents, size_t size, size_t nmemb, std::string* userp) {
  size_t totalSize = size * nmemb;
  userp->append((char*)contents, totalSize);
  return totalSize;
}

// === SSE streaming write callback ===========================================
// The fold state, the fold, and the finalizer live in core/sse_state.h.

size_t SseWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* s = static_cast<nexus::SseState*>(userdata);
  const size_t n = size * nmemb;
  if (!s || !s->adapter) return 0;  // abort transfer (CURLE_WRITE_ERROR)
  // Keep the first bytes verbatim (bounded): on a non-200 the server's
  // error body arrives here and the SSE adapter cannot parse it.
  if (s->rawHead.size() < 4096) {
    const size_t room = 4096 - s->rawHead.size();
    s->rawHead.append(ptr, std::min(room, n));
  }
  // Wire-level aliveness: ANY bytes (including keepalives) prove the
  // connection is live. The stall clock touches HERE, not on visible
  // deltas — a reasoning model legitimately streams silent-thinking
  // stretches.
  s->stall.touch(std::chrono::steady_clock::now());
  std::vector<nexus::SseEvent> events;
  if (!s->adapter->feed(ptr, n, events)) {
    s->hardFail = true;  // caller's post-flight check triggers the fallback
    return 0;            // abort transfer
  }
  for (const auto& e : events) foldSseEvent(*s, e);
  return n;
}

/// Catalog provider id for this configuration: the first provider block's
/// explicit `catalog_provider`, else its `name`. Empty = global-only lookup.
static std::string catalogProviderFor(const nexus::LlamaConfig& cfg) {
  for (const auto& p : cfg.providers) {
    if (!p.catalogProvider.empty()) return p.catalogProvider;
    if (!p.name.empty()) return p.name;
  }
  return "";
}

// Resolve a model's context window against the disk-cached catalog, scoped
// to the configured provider. On a MISS do ONE synchronous refresh and
// retry — cache AGE is not a valid miss signal. First miss costs one fetch
// per process; steady state costs nothing.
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
constexpr long kSyncRequestTimeoutSeconds = 1800;  // 30 min — reasoning requests can sit unresolved for minutes
constexpr long kListTimeoutSeconds = 30;
/// The memory block's TOKEN BUDGET: the block rides the system prompt
/// (outside the compacted span), so an unbounded block is a hole no
/// compaction can close. The budget lives in context_manager.h.
}  // namespace

// Build a structured one-line HTTP diagnostic suffix for the InflightHTTP
// failure paths: the req id, session, HTTP code, the curl result code, the
// effective URL and a body snippet — enough to tell two concurrent requests
// apart. `easy` can be null, so the URL is extracted defensively.
// Transient-transport classification: rotate+retry these curl failures
// through the provider pool (bounded by InflightRequest::transportRetries).
// Operator cancels (ABORTED_BY_CALLBACK) and configuration-class failures
// stay fatal.
static bool isTransientCurlResult(CURLcode r) {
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

// parseJsonObject lives in envelope_text.h — the typed-parse gate: a JSON
// OBJECT is part of every structured payload's definition; scalar/array
// roots parse as FAILURE. Trailing content after valid JSON is TOLERATED.

// sanitizeAssistantProse + extractReadableAssistantText live in
// envelope_text.h — envelope-shaped prose NEVER persists as assistant text.

void LlamaClient::setSystemPrompt(const std::string& prompt) {
  std::lock_guard<std::mutex> lock(mutex_);
  systemPrompt_ = prompt;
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
      responseFormat_ = schema["response_format"];
    }
  }
  Logger::log("Applied schema: " + schemaName, Logger::INFO, "llama_client");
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

void LlamaClient::setUsageSink(UsageSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  usageSink_ = std::move(sink);
}

/// Publish the counters to the usage sink (the per-child usage channel).
///
/// The snapshot is taken UNDER the lock and the sink is called AFTER the lock
/// is released — a callback under `mutex_` would deadlock.
void LlamaClient::publishUsage_() {
  UsageSink sink;
  UsageTotals snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sink = usageSink_;
    if (!sink) return;
    snapshot = usageTotals_;
    snapshot.maxContextTokens = config_.maxContextTokens;
  }
  sink(snapshot);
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
  // QUEUE ONLY — never abort the in-flight request: both references admit
  // steers at the NEXT REQUEST BOUNDARY (after tool settlement / at turn
  // close). Drains live in ToolCallPending and ParsingReply.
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
    // THE ENVIRONMENT SPEAKING (a job/subagent settle) — its own one-liner,
    // never the operator's steer wording.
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

void LlamaClient::reloadTools() {
  if (toolManager_) {
    toolManager_->reload();
  }
}

bool LlamaClient::init(const LlamaConfig& config) {
  config_ = config;

  // Seed the key rotator pool. Multi-provider path wins when present: each
  // entry is a fully-configured (url, key, model, knobs) Provider. Legacy
  // single-URL/multi-key configs synthesize one Provider per key.
  rebuildKeyPool();

  // THE DISTILL ROLE'S PROVIDER: the memory distiller dispatches to the
  // providers RESERVED for the "distill" role. With no such provider the
  // distiller is DISABLED — say so loudly at startup.
  if (!config_.providers.empty() &&
      nexus::roleProviderPool(config_.providers, nexus::kDistillRole).empty()) {
    Logger::log("[distill] NO provider carries role=\"distill\" — the memory "
                "distiller is disabled (its calls are refused, not silently "
                "sent to the chat rotation)",
                Logger::WARN, "llama_client");
  }

  // Backfill config_.model from providers when it's still empty — the flat
  // field arrives empty unless the config set `inference.model` alongside
  // provider entries.
  if (config_.model.empty() && !config_.providers.empty()) {
    config_.model = config_.providers.front().model;
  }

  // Resolve the context window at startup. PRECEDENCE (no silent guessing):
  // the PROVIDER POOL's floor (smallest declared window wins) → an explicit
  // inference.max_context_tokens → the model catalog → 0 = unresolved (warned
  // loudly, never a fallback number).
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
// config_.apiKeys: one Provider per distinct key, sharing the top-level
// apiUrl/model + inference settings.
void LlamaClient::rebuildKeyPool() {
  if (!config_.providers.empty()) {
    // THE ROLE SPLIT: the general chat pool holds the providers tagged "" or
    // "assistant"; a provider reserved for another role does NOT ride the
    // chat rotation — it answers that role's calls only.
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

void LlamaClient::resetWindowPeak() {
  std::lock_guard<std::mutex> lock(mutex_);
  // THE MEASURED BASELINE DIES WITH THE SHAPE: a compaction replaces the
  // covered span with a checkpoint, so the previous prompt count no longer
  // describes this context.
  promptMeasurement_ = PromptMeasurement();
  /// THE GAUGE IS THE SHAPE THE NEXT REQUEST SHIPS: monotonic WITHIN a shape
  /// (noteUsage_ peaks = max on every response); ONE DROP at each sanctioned
  /// shape change (session/model switch, compaction), landing on the DERIVED
  /// occupancy of the new shape. Mutex order is llama→ctx (dbMutex_); no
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
      // THE CALIBRATION: the derived occupancy is a chars/4 estimate, not
      // comparable to the provider's numbers. The stored peak IS the
      // provider's own count of the pre-compaction shape, so it calibrates
      // the estimate: derived x (peak / whole).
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
  // tokenizer) — the previous model's measurement says nothing about this one.
  promptMeasurement_ = PromptMeasurement();
  // Context window precedence (same as init, since /model and /sessions can
  // switch models live): the PROVIDER POOL's floor → an explicit
  // inference.max_context_tokens → the catalog → 0 = unresolved + loud
  // warning. Never carry the previous model's window over.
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

namespace {
/// The mode-aware nudge for native-tools requests whose reply carried a
/// tool-call structure as text. Native-mode nudges must NOT teach the
/// envelope — it does not exist on that transport.
std::string nativeToolsNudge() {
  return "Your previous reply contained a tool call (or JSON structure) "
         "written as plain text. Do NOT write tool calls as text. Either "
         "invoke the tool through the tool-calling mechanism, or reply "
         "in plain prose for the user.";
}

/// Bound a tool result for the ToolEvent while keeping JSON-envelope results
/// VALID — the UI re-parses the result, so a plain byte cap would degrade
/// the row to a raw truncated dump. JSON objects get their string fields
/// trimmed (largest first); non-JSON results byte-cap exactly as before.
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
// the `std::string` pointed to by `userptr`.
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

// Build the per-attempt curl_easy_setopt chain for one HTTP attempt against
// `provider`: URL, headers, POSTFIELDS, WRITEDATA, HEADERDATA and the static
// setopts. Does NOT call curl_easy_perform and does NOT add the easy handle
// to any multi — the caller owns the I/O dispatch. The request body is
// stashed on `req.requestBody` so curl's POSTFIELDS pointer stays valid for
// the in-flight transfer (the body outlives this call in the async path).
std::string LlamaClient::buildAndStartAttempt(InflightRequest& req,
                                              const Provider& provider) {
  // Static (per-call, not per-attempt) setopts — idempotent. They are
  // re-applied per attempt because the same easy handle may be recycled
  // across iterations.
  curl_easy_setopt(req.easy, CURLOPT_WRITEFUNCTION, WriteCallback);
  // TLS verification ON by default; a provider must explicitly opt out via
  // `insecure_skip_tls_verify` (self-signed dev endpoints only).
  curl_easy_setopt(req.easy, CURLOPT_SSL_VERIFYPEER,
                   provider.insecureSkipTlsVerify ? 0L : 1L);
  curl_easy_setopt(req.easy, CURLOPT_SSL_VERIFYHOST,
                   provider.insecureSkipTlsVerify ? 0L : 2L);
      curl_easy_setopt(req.easy, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(req.easy, CURLOPT_TIMEOUT, kSyncRequestTimeoutSeconds);
  // Body size ceiling — caps runaway responses before they OOM the
  // WriteCallback accumulator.
  curl_easy_setopt(req.easy, CURLOPT_MAXFILESIZE, 10L * 1024L * 1024L);
  curl_easy_setopt(req.easy, CURLOPT_HEADERFUNCTION, retryAfterHeaderCallback);
  // Cancelling: the cancel flag is honored (kills the in-flight request on
  // CancelCurrent()). A non-zero return aborts the transfer with
  // CURLE_ABORTED_BY_CALLBACK. The lambda is converted to a function pointer
  // explicitly (curl's setopt is variadic; a bare lambda would be an object).
  curl_easy_setopt(req.easy, CURLOPT_XFERINFOFUNCTION,
                   +[](void* self, curl_off_t, curl_off_t, curl_off_t,
                      curl_off_t) -> int {
                     auto* me = static_cast<nexus::LlamaClient*>(self);
                     return me && me->isCancelRequested() ? 1 : 0;
                   });
  curl_easy_setopt(req.easy, CURLOPT_XFERINFODATA, this);
  curl_easy_setopt(req.easy, CURLOPT_NOPROGRESS, 0L);

  // Build the per-provider request body: max_tokens_param, send_top_k,
  // send_repetition_penalty, send_response_format, etc. each take effect
  // here. We rebuild on every attempt because the rotator may have moved us
  // to a different provider after a 429.
  const bool wantStream =
      req.streamRequest && provider.sendStream && req.sseState != nullptr;
  Json::Value request = buildRequestBody(provider, req.messages, req.tools,
                                          req.responseFormatSnap, req.sendToolChoice,
                                          wantStream);
  // Output-budget clamp: max_tokens is the OUTPUT budget, but a config that
  // sets it equal to the model's CONTEXT window makes every request exceed
  // that window (the prompt tokens ride ON TOP of max_tokens). The window is
  // resolved at runtime, so clamp here — where both numbers are known.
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
  // serializeRequestBody pins indentation + precision (jsoncpp's default
  // 17-significant-digit output writes 0.95 as "0.94999999999999996").
  std::string body = nexus::serializeRequestBody(request);

  // ----- Env-gated request dump (repro aid) --------------------------------
  // Set LLAMA_DUMP_REQUEST_DIR to a writable directory and every outgoing
  // attempt's exact body lands there as req-<reqId>-<seq>.json.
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

  // ----- DEBUG: log whether response_format is actually in the shipped body.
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

  // Point the handle at THIS provider's endpoint. (The caller no longer
  // pins CURLOPT_URL — that was a single-endpoint assumption.)
  curl_easy_setopt(req.easy, CURLOPT_URL, provider.apiUrl.c_str());

  // Rebuild headers fresh: free any prior list, append Content-Type + the
  // current provider's Authorization header. The slist anchor is stashed on
  // req.attemptHeaders so the post-I/O caller can free it once the request
  // has gone out — we must NOT free it here (curl borrows the pointer).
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
  // in-flight transfer.
  req.requestBody = std::move(body);
  curl_easy_setopt(req.easy, CURLOPT_POSTFIELDS, req.requestBody.c_str());

  // Capture Retry-After for THIS attempt only.
  req.retryAfterThisAttempt.clear();
  // The response accumulator is per-ATTEMPT: the streaming branch never
  // writes it, so a stale success body from an earlier attempt surfaced in
  // the 429 diagnostics. Clearing here covers BOTH branches.
  req.responseBody.clear();
  curl_easy_setopt(req.easy, CURLOPT_HEADERDATA, &req.retryAfterThisAttempt);

  // Per-attempt response accumulator. We reset + bind fresh on every attempt
  // so a re-armament (tool iteration, 429 retry, nudge) doesn't concatenate a
  // stale prior-attempt body into the new response.
  if (wantStream) {
    if (req.sseState) req.sseState->resetForAttempt(provider.sseAdapter);
    curl_easy_setopt(req.easy, CURLOPT_WRITEFUNCTION, SseWriteCallback);
    curl_easy_setopt(req.easy, CURLOPT_WRITEDATA, req.sseState);
    // Zombie-stream guard: LOW_SPEED_* aborts when the transfer drops below
    // 1 byte/s for Provider::stallTimeoutS seconds. STREAMING-ONLY: a
    // non-streaming reasoning request legitimately sits at zero bytes for
    // minutes, so the guard is reset to 0 on the else-branch.
    // Per-request appdata watch: keepalives defeat the LOW_SPEED byte
    // counter, so the clock touches on ANY byte, not on visible deltas.
    req.sseState->stall.arm((long long)std::max(1, provider.stallTimeoutS) * 1000,
                             std::chrono::steady_clock::now());
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_TIME,
                     (long)(req.sseState->stall.budgetMs / 1000));
  } else {
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_LIMIT, 0L);
    curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_TIME, 0L);
    // (responseBody was cleared above for BOTH branches — the per-attempt
    // invariant covers streaming attempts too.)
    curl_easy_setopt(req.easy, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(req.easy, CURLOPT_WRITEDATA, &req.responseBody);
  }

  // The per-attempt header list (`hdrs`) is owned by curl after
  // CURLOPT_HTTPHEADER — the caller frees it after the I/O dispatch by
  // resetting CURLOPT_HTTPHEADER to nullptr. We do NOT free it here (the
  // list must survive until curl's request is sent).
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
  // WHICH ROTATOR BACKS THIS CALL: the role-filtered `altRotator` (the
  // distiller's own pool) or the global chat rotator. The selected rotator
  // owns the retry loop; the global one stays untouched.
  ApiKeyRotator* rotator = altRotator ? const_cast<ApiKeyRotator*>(altRotator)
                                      : &keyRotator_;
  rotator->reset(); // fresh logical request
  const StreamSink sinkSnap = streamSinkSnapshot();

  // Cache static setopts once. buildAndStartAttempt re-applies them per
  // attempt (idempotent), so the per-attempt work stays minimal.
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
  curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, 10L * 1024L * 1024L);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, retryAfterHeaderCallback);

  // Carrier for the per-attempt state that buildAndStartAttempt needs to
  // touch. We do NOT populate the original PromptRequest fields — the sync
  // path doesn't collect them. The carrier is destroyed at function exit; its
  // destructor runs no curl cleanup (easy is the caller's handle).
  InflightRequest reqCarrier;
  reqCarrier.easy = curl;
  reqCarrier.messages = messages;
  reqCarrier.responseFormatSnap = responseFormat;
  reqCarrier.tools = tools;
  reqCarrier.sendToolChoice = sendToolChoice;

  // Streaming state: owned here (stack), borrowed by the carrier each attempt.
  // buildAndStartAttempt picks SseWriteCallback iff streamRequest &&
  // provider.sendStream.
  SseState sse;
  sse.onText = &sinkSnap.onText;
  sse.onReasoning = &sinkSnap.onReasoning;
  reqCarrier.sseState = &sse;
  reqCarrier.streamRequest = stream;

  bool nativeToolsShipped = false;  // set per attempt by perform()

  auto perform = [&](const Provider& provider) -> HttpAttemptResult {
    const bool streamAttempt =
        reqCarrier.streamRequest && provider.sendStream;
    // Native-mode bookkeeping: the LAST attempt's value is what served the
    // final body (rotation overwrites per attempt).
    nativeToolsShipped =
        provider.sendNativeTools && tools.isArray() && !tools.empty();
    // buildAndStartAttempt sets URL, headers, POSTFIELDS, WRITEDATA and the
    // static setopts, and stashes the per-attempt accumulators on reqCarrier.
    buildAndStartAttempt(reqCarrier, provider);

    CURLcode curlRes = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    // Free the per-attempt header list (curl copied the strings). Detach it
    // from the easy handle so a stale pointer can't survive the next attempt.
    curl_slist_free_all(reqCarrier.attemptHeaders);
    reqCarrier.attemptHeaders = nullptr;
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);

    HttpAttemptResult result;
    result.httpCode = httpCode;
    result.body = std::move(reqCarrier.responseBody);
    result.retryAfterHeader = reqCarrier.retryAfterThisAttempt;
    // A streaming attempt never fills responseBody (the SSE callback owns the
    // bytes), so fall back to the raw wire head for the diagnostic.
    if (result.body.empty() && httpCode != 200 && !sse.rawHead.empty())
      result.body = sse.rawHead;

    if (streamAttempt) {
      // Flush the adapter's trailing partial frame, fold it, and ask the
      // adapter whether the response was SSE at all (the shared finalizer).
      char* ct = nullptr;
      curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
      const nexus::SseFinish fin =
          nexus::finishSseAttempt(sse, ct ? ct : "");
      bool usable = (curlRes == CURLE_OK) && httpCode == 200 && !fin.hardFail &&
                    fin.adapterAccepts;
      // 429/5xx are NOT "stream unusable" — they are transient and must flow
      // back through the retry loop as a streaming retry. Downgrading them to
      // a non-streaming retry would abandon streaming for the whole turn.
      const bool transientHttp = (httpCode == 429 || httpCode == 500 ||
                                  httpCode == 502 || httpCode == 503 ||
                                  httpCode == 504);
      if (usable) {
        result.body = fin.body;
      } else if (transientHttp) {
        // Leave result.body as the accumulate body; the outcome below drives
        // the retry — the next attempt is a stream again.
        result.body.clear();
      } else {
        // The endpoint genuinely can't stream (bad response format, adapter
        // rejection, hard parse failure) — one non-streaming retry with a
        // local provider copy, transparent to the caller.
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
      // connection, TLS blip, DNS) rotate like 429/5xx; the retry loop's
      // backoff driver bounds them. Cancel + config-class failures stay fatal.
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
    } else if (httpCode == 500 || httpCode == 502 ||
               httpCode == 503 || httpCode == 504) {
      result.outcome = HttpAttemptOutcome::Retryable5xx;
    } else {
      // A 400 with a context-length overflow body is ACTIONABLE — classify it
      // distinctly so the retry loops can run ONE salvage compaction pass.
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
  // request: 10 attempts gives the loop ~5 full rotations + 4 sleeps.
  // fallbackRetryAfter: the sleep when the 429 carries NO Retry-After header.
  constexpr std::size_t kMaxAttempts = 10;
  constexpr auto kFallbackRetryAfter = std::chrono::milliseconds(15000);

  HttpAttemptResult final =
      driveHttpRetry(perform, *rotator, sleepFor, kMaxAttempts,
                     kFallbackRetryAfter);

  if (final.outcome == HttpAttemptOutcome::Success) {
    // Round-robin: bump currentIndex_ so the next logical request starts on
    // the next provider.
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

// GET <modelsUrl>/models to enumerate the catalog a provider exposes. Handled
// without the strict response_format; the body is a flat {"data":[{id,...}]}.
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
      // Use the first provider in the pool — the same rotation target a chat
      // call starts from.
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
  // A measurement belongs to ONE session and ONE model: another session's or
  // another model's count says nothing about this prompt.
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
  // Cached prefix: `uncachedInput` is the real per-turn growth; subtracting
  // the cache hit keeps the context gauge from running away.
  const TokenAccounting acct = accountUsage(usage);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // THE MEASURED PROMPT BASELINE: the provider's own prompt count,
    // anchored to the newest history row this request shipped. The next
    // turn's compaction floor is this count + the rows appended since. The
    // anchor must be a REAL row (row ids start at 1).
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
    // Persist a per-session snapshot (agent_memory KV, session-scoped) so a
    // restarted session's gauge shows the last-known real occupancy. NOTE: we
    // hold mutex_ here, but ContextManager never calls back into LlamaClient.
    persistUsageSnapshot(currentSessionId_);
  }
  // THE USAGE PUBLISH (outside the lock scope — the sink's callback must
  // never run under mutex_).
  publishUsage_();
}

/// THE USAGE SNAPSHOT PERSISTENCE (the gauge's durable twin).
///
/// Called after every request's usage AND after every compaction — the
/// compaction RESETS the gauge, so the snapshot must follow it. THE CALLER
/// HOLDS mutex_ (a nested lock would deadlock).
void LlamaClient::persistUsageSnapshot(const std::string& sessionId) {
  if (!ctxManager_ || sessionId.empty()) return;
  // Persist the PEAK, not the last request's count: providers re-tokenize
  // the same history differently, so a restart seeded the lower value and the
  // gauge read as "fluctuating down". The peak only falls at compaction.
  ctxManager_->setMemory(sessionId, "usage.prompt_tokens",
                         std::to_string(usageTotals_.peakWindowTokens));
  ctxManager_->setMemory(sessionId, "usage.input_tokens",
                         std::to_string(usageTotals_.inputTokens));
  ctxManager_->setMemory(sessionId, "usage.output_tokens",
                         std::to_string(usageTotals_.outputTokens));
}

std::string LlamaClient::generateRaw(const std::string& prompt,
                                    const std::string& systemPrompt,
                                    const std::string& role) {
  // NO ROLE — the general chat pool: the compaction summarizer rides it and
  // must never be refused because a role pool is unconfigured.
  if (role.empty()) {
    Logger::log("[raw-call] role=general pool=chat", Logger::INFO,
                "llama_client");
    return doRawGenerate(prompt, systemPrompt, nullptr);
  }

  // THE ROLE-DISPATCHED POOL: the providers RESERVED for this role. The
  // snapshot is taken under mutex_ (the config can be reloaded while the
  // background capture thread runs).
  std::vector<Provider> pool;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    pool = nexus::roleProviderPool(config_.providers, role);
  }
  if (pool.empty()) {
    // HONEST ERROR — the call never silently borrows the chat rotation.
    Logger::log("[raw-call] role=" + role +
                    " — NO provider is configured for that role (the call is "
                    "refused; add a provider block with \"role\": \"" + role +
                    "\")",
                Logger::WARN, "llama_client");
    return "Error: no provider configured for role '" + role + "'";
  }
  // THE CALL'S SHAPE, OBSERVABLE: which endpoint answers the role, which
  // model, and whether thinking is off.
  const Provider& first = pool.front();
  Logger::log("[raw-call] role=" + role + " providers=" +
                  std::to_string(pool.size()) + " first=" +
                  (first.name.empty() ? std::string("<unnamed>") : first.name) +
                  " model=" + first.model + " thinking=" +
                  (first.disableThinking ? "off" : "on"),
              Logger::INFO, "llama_client");
  // The role's OWN rotator — the chat rotation stays untouched.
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
    // role filtering). prevSummary non-empty = the consolidating update: ONE
    // consolidated checkpoint replaces the stack.
    summary = generateRaw(nexus::buildCompactionPrompt(cmsgs, prevSummary));
  } catch (...) {
    Logger::log("Context compaction: summarizer call threw; the caller "
                "keeps its previous shape",
                Logger::WARN, "llama_client");
    return "";
  }
  // Strip the strict-envelope habit some models carry: a JSON-looking or
  // empty summary is treated as failure (graceful degradation).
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
// no tool-call loop, no response_format, no envelope post-processing.
std::string LlamaClient::doRawGenerate(const std::string& prompt,
                                       const std::string& systemPrompt,
                                       const ApiKeyRotator* altRotator) {
  CURL* curl = curl_easy_init();
  if (!curl) return "Error: curl init failed";

  // THE CALLER'S SYSTEM PROMPT. The default is the compaction's neutral
  // summarization prompt, but a caller with a DIFFERENT contract (the memory
  // distiller — its JSON array) must pass its own: the system prompt outranks
  // the user message.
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
  // buildRequestBody omits response_format entirely. `altRotator` = the
  // role-dispatched pool; null = the general chat pool.
  auto result = performWithRotation(curl, messages,
                                    Json::Value{},       // tools
                                    Json::Value{},       // no response_format
                                    /*sendToolChoice=*/false,
                                    /*stream=*/false,
                                    altRotator);
  curl_easy_cleanup(curl);

// Unwrap the OpenAI/NIM chat-completion envelope and return the content.
// Failures (non-200, empty choices, missing content, JSON parse error)
// propagate as an empty string so a transient hiccup degrades to the plain
// sliding window (no failed turn).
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
// processAsyncBatch — libcurl-multi dispatch loop
// ============================================================================
//
// The inference thread reads PromptRequests off the mailbox, builds an
// InflightRequest for each, and drives libcurl's internal poll to overlap
// in-flight HTTP transfers under kMaxInflight. A prompt's tool-call
// iterations stay sequential inside stepInflight's continuation — one
// prompt's rounds MUST NOT overlap.
//
// ZERO new application threads: stop() reaping is curl_multi_cleanup +
// curl_easy_cleanup — no std::thread join, because no thread was spawned.

// Per-request appdata stall computation: the ms remaining until the OLDEST
// live streaming request exceeds its silence budget (SseState::stall).
// 0 = no live stream. REQUEST-SCOPED — a child request cannot disarm or
// refresh the parent's watch.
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
    const long long clamped = r.sseState->stall.remainingMs(now);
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
  // the easy handles, their header slists, and any multi membership leak).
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
// BuildingBody request does the first buildAndStartAttempt + transitions to
// InflightHTTP (returning true so we curl_multi_add_handle here). It can also
// reach Done immediately, in which case we emit + cleanup here.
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
    it->finalContent = nexus::envelopeOf(
        std::string("Error: bad_alloc in BuildingBody phase (") + e.what() + ")");
  } catch (const std::exception& e) {
    Logger::log(std::string("[dispatch] BuildingBody kick stepInflight threw: ")
                + e.what() + " session=" + it->sessionIdSnap,
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalContent = nexus::envelopeOf(
        std::string("Error: ") + e.what() + " (BuildingBody phase)");
  }
  if (it->phase == InflightPhase::Done) {
    try {
      if (it->external) externalResult_ = it->finalContent;
      emitReplyAndLog(*it, replySink);
    } catch (const std::exception& e) {
      // emitReplyAndLog points the reply-sink emit + ctxManager row-write
      // tail; a length_error or bad_alloc there MUST NOT take the inference
      // thread down. We log the offender + skip the emit/db tail for this one
      // request.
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

// 3.5 Drive the multi: the wait returned because fds moved (or a deadline
// fired) — curl_multi_perform progresses every live transfer and queues
// completion messages for block 4.
{
  int stillRunning = 0;
  curl_multi_perform(multi, &stillRunning);
}

// 4. Pull completions. Each CURLMSG_DONE drives one stepInflight call for
// the request bound to that easy handle. stepInflight's return value tells
// the loop whether to re-add the easy handle or to keep it parked (a
// backoff timer drives the parked case). Done requests emit + cleanup here.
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
    it->finalContent = nexus::envelopeOf(
        std::string("Error: bad_alloc in post-HTTP phase (") + e.what() + ")");
  } catch (const std::exception& e) {
    Logger::log(std::string("[dispatch] completion-pull stepInflight threw: ")
                + e.what() + " session=" + it->sessionIdSnap +
                " httpCode=" + std::to_string(it->lastHttpCode),
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalContent = nexus::envelopeOf(
        std::string("Error: ") + e.what() + " (post-HTTP phase)");
  }
  if (it->phase == InflightPhase::Done) {
    try {
      if (it->external) externalResult_ = it->finalContent;
      emitReplyAndLog(*it, replySink);
    } catch (const std::exception& e) {
      // See BuildingBody-emit catch above: emitReplyAndLog's tail can throw.
      // Localize the damage: log + skip just this request's reply tail.
      Logger::log(std::string("[dispatch] completion-pull emitReplyAndLog threw: ")
                  + e.what() + " session=" + it->sessionIdSnap +
                  " httpCode=" + std::to_string(it->lastHttpCode),
                  Logger::ERROR, "llama_client");
    }
    // Free the post-I/O header list and reset the easy handle's HTTPHEADER
    // binding so no stale pointer survives into a future attempt.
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
// AwaitingRetryBackoff→BuildingBody transition re-runs buildAndStartAttempt
// + sets phase to InflightHTTP. We own the multi re-add here.
auto now = std::chrono::steady_clock::now();
// Iterator loop (not range-for) so the catch paths below can ERASE the
// request on Done. A Done entry left in inflight_ never matches again, so
// inflight_ would never empty and the wait would fall into the poll
// fallback forever — a permanent spin.
for (auto it = inflight_.begin(); it != inflight_.end(); /* bumped in body */) {
  auto& r = *it;
  if (r.phase == InflightPhase::AwaitingRetryBackoff &&
      r.retryReadyAt <= now) {
    // stepInflight from AwaitingRetryBackoff rotates to the next provider +
    // rebuilds the attempt body + transitions to InflightHTTP.
    bool reAdd = false;
    try {
      reAdd = stepInflight(r);
    } catch (const std::bad_alloc& e) {
      Logger::log(std::string("[dispatch] backoff re-arm stepInflight threw "
                  "bad_alloc: ") + e.what() +
                  " session=" + r.sessionIdSnap + " iter=" + std::to_string(r.iteration),
                  Logger::ERROR, "llama_client");
      r.phase = InflightPhase::Done;
      r.finalContent = nexus::envelopeOf(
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
      r.finalContent = nexus::envelopeOf(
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
// added/re-armed this iteration start connecting immediately, and a transfer
// that already FAILED must not sit unread in curl's queue through the whole
// wait. NEVER enter the wait with unprocessed completions.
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
      dit->finalContent = nexus::envelopeOf(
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
// 0.5 Appdata-stall expiry: on expiry the stalled streaming request takes the
// SAME rotate-once/honest-error chain as the curl LOW_SPEED zombie guard —
// the watchdog exists because keepalives defeat that guard.
if (appdataStallDeadlineMs(inflight_) <= 1) {
  for (auto reqIt = inflight_.begin(); reqIt != inflight_.end(); ++reqIt) {
    auto& r = *reqIt;
    if (r.phase != InflightPhase::InflightHTTP || !r.streamRequest ||
        !r.sseState)
      continue;
    const long long budget =
        r.sseState->stall.budgetMs > 0 ? r.sseState->stall.budgetMs : 60000;
    if (r.sseState->stall.elapsedMs(std::chrono::steady_clock::now()) < budget)
      continue;  // a different request expired; only the oldest fires
    Logger::log("[async-http] appdata stall (req=" +
                    std::to_string(r.reqId) + " no visible data for " +
                    std::to_string(budget / 1000) + "s) — rotating",
                Logger::WARN, "llama_client");
    // Operator rule: walk ALL providers before erroring — each silent budget
    // advances to the next one; the honest envelope comes only when the
    // rotator has exhausted the pool.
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
    // DRAIN INLINE: a request killed OUTSIDE the completion-pull never
    // generates a CURLMSG_DONE, so a bare phase=Done parks it in `inflight_`
    // forever. Emit + cleanup + erase here, mirroring the pre-wait drain.
    curl_multi_remove_handle(multi, r.easy);
    r.phase = InflightPhase::Done;
    r.finalContent = nexus::envelopeOf(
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

  // Control messages (kind=Control) are control-plane verbs — route them to
  // the caller's ControlSink in mailbox order; they never become inflight_
  // HTTP turns. Prompts proceed to the turn admission below.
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
  // Prompt assembly runs at enqueue time. A length_error or bad_alloc from
  // any of it MUST NOT take the inference thread down — we drop just THIS
  // PromptRequest. The easy handle is allocated before the try and freed on
  // the throw path; on the no-throw path ownership moves into ireq.
  CURL* rawEasy = curl_easy_init();
  if (!rawEasy) {
    Logger::log("processAsyncBatch: curl_easy_init failed; dropping req",
                Logger::WARN, "llama_client");
    return;
  }
  try {
    // Per-request setup mirroring the synchronous path's inline work.
    //
    // === SNAPSHOT, NOT SETTER ============================================
    // Under N=4 concurrency a request B's setters firing between request A's
    // setup and A's HTTP flight would clobber A's perspective. Instead we
    // snapshot everything onto `ireq.*Snap` and read ONLY off `req.*Snap`.
    InflightRequest ireq;
    ireq.reqId = sNextReqId.fetch_add(1, std::memory_order_relaxed);
    ireq.sessionIdSnap = currentSessionId_;
    ireq.prompt = req.prompt;
    ireq.easy = rawEasy;
    rawEasy = nullptr;  // ownership transferred to ireq
    ireq.multi = multi;

    // === Freeze the mutable config snapshot under mutex_ ==================
    // Concurrent admin setters can't race with our reads; the lock is
    // released immediately, never held across curl multi work.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ireq.cfgSnap = config_;
      ireq.systemPromptSnap = systemPrompt_;
      ireq.responseFormatSnap = responseFormat_;
      // StreamSink snapshot: the SseState's sink pointer must survive the
      // whole turn, so it's frozen onto the request.
      ireq.streamSinkSnap = streamSink_;
    }

    // A prompt turn carries the user's text AS-IS — the model should see the
    // operator's raw text in this role.
    ireq.fullPrompt = req.prompt;

    ireq.phase = InflightPhase::BuildingBody;
    ireq.external = external;  // P3: external turns capture at Done
    inflight_.push_back(std::move(ireq));
    inFlightCount_.store(inflight_.size());
    Logger::log("[async-batch] inflight_ add size=" +
                    std::to_string(inflight_.size()),
                Logger::DEBUG, "llama_client");
    if (turnSink) turnSink(true);  // turn admitted → UI busy
    // CRITICAL: a fresh turn must CLEAR any latched operator cancel — the
    // async admission path never did, so one Esc permanently poisoned the
    // progress callback and every subsequent request aborted at its first
    // progress tick. The steer-abort latch is cleared here too.
    resetCancel();

    // The request is now in `inflight_` at phase BuildingBody. The
    // completion-pull loop calls stepInflight for it on the very next
    // iteration, which fires buildAndStartAttempt + curl_multi_add_handle.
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
  // via the call site.
  if (kMaxInflight == 0) kMaxInflight = 4;

  // Monotonic per-process request ID source. Assigning to ireq.reqId at drain
  // time gives every InflightRequest a stable identifier the dispatch-loop
  // and stepInflight error paths can print so the operator can correlate
  // multi-line logs to a single request.

  CURLM* multi = curl_multi_init();

  // === Entry: capture the reply emit hook once before the dispatch loop
  // starts running — this local copy is immutable for the loop's lifetime.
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

  // Container is std::list<InflightRequest>: the request holds curl-bound
  // pointers into its OWN std::string members (CURLOPT_WRITEDATA=
  // &req.responseBody, CURLOPT_POSTFIELDS=req.requestBody.c_str(), …). A
  // std::vector reallocation would move every existing request — libstdc++
  // steals the string's heap buffer, but the curl pointers stay bound to the
  // OBJECT's address, so curl would write into freed memory. List nodes have
  // STABLE addresses.
  inflight_.clear();
  std::list<InflightRequest>& inflight = inflight_;
  // [wait] diagnostic state: the gate in block 6 emits on live-stream
  // transitions, not every return (per-return logging flooded ~25/sec).
  bool prevLiveStream = false;
  while (running.load()) {
    // 0. Background jobs: pump live pipes/rings and settle finished jobs at
    // the top of EVERY iteration. Post-wake job maintenance drains live
    // pipes, reaps and settles — job-pipe readability is a first-class wake
    // event in the single wait, so an idle job costs zero wakeups.
    if (jobPump) jobPump();
    if (subagentPump) subagentPump();  // background children (Task 2)

    // 0.5 Appdata-stall expiry (shared with the external-drive path).
    handleAppdataExpiry(multi, replySink, turnSink);
    // 1. Drain mailbox while we have headroom under kMaxInflight.
    //
    // When NOTHING is in flight, block on the mailbox condvar via
    // concurrency::receive() so the worker sleeps until a real PromptRequest
    // lands — zero CPU while idle. Blocking receive() is SAFE only here:
    // there is no outstanding HTTP whose socket completion we must service.
    // Once a request is in flight we must drive curl_multi_poll to service
    // socket fd activity, so the drain uses a short non-blocking
    // receiveTimeout(0) poll and the multi-poll owns the wait. enqueueRequest
    // (shared by the drain loop AND the park sites) performs the per-request
    // setup: the park's receiveTimeout POPS the front mailbox message on
    // wake, so a prompt arriving mid-park MUST land here.
    auto enqueueRequest = [&](PromptRequest& req) {
      enqueueRequestImpl(req, multi, controlSink, turnSink, /*external=*/false);
    };

    // 1. Admission is CONSUME-ONLY — and the doorbell is eaten ONLY when we
    // can actually pop: the byte posted by send() is the wake event in the
    // wait below. Draining it while a message sits queued behind a FULL
    // inflight window is a lost wakeup.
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
    // Wake sources, all fd- or deadline-driven (zero polling): the mailbox
    // doorbell (eventfd; send() posts a byte after enqueue), curl sockets via
    // `multi` (live HTTP transfers), live background-job pipes (registered as
    // CURL_WAIT_POLLIN), and a real deadline when one exists: the earliest
    // retry-backoff retryReadyAt or a staged-kill grace expiry.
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
      // Stall diagnostics: GATED to state changes — the unconditional
      // per-return form flooded the log at ~25 lines/sec during healthy
      // streaming. Emits when a live stream APPEARS, and when a wait
      // consumes its FULL budget (the true stall signature).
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

// The typed session log's writer. The payload's surfaceOp goes FIRST for the
// surface events (the fold reads it with a scanner that takes the first
// match). The event payload's JSON is compact — the log's rows are read back
// and folded, not displayed.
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

// The message's text for the estimator AND the summarizer: the content plus
// the tool calls — the assistant's calls ARE part of what the model said.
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

  // THE SURFACE: the log's fold — the model's view IS the log now. A session
  // with no events yet has nothing to compact.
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
  std::vector<std::string> nodeRoles(fold.nodes.size());
  std::map<long long, std::size_t> indexBySeq;
  for (std::size_t i = 0; i < fold.nodes.size(); ++i)
    indexBySeq[fold.nodes[i].seq] = i;
  for (const auto& m : projected) {
    if (m.role == "system") continue;
    const std::string text = messageText(m);
    view.push_back(nexus::CompactionMsg{m.seq, m.role, text});
    // Align the selector's per-node data by SEQ, never by array position:
    // the projection skips a node whose payload is not an object, so a
    // positional walk can shift every role/token after it.
    auto it = indexBySeq.find(m.seq);
    if (it == indexBySeq.end()) continue;
    nodeTokens[it->second] = nexus::estimateTokens(text);
    nodeRoles[it->second] = m.role;
  }
  if (view.empty()) return false;

  // THE OCCUPANCY: the provider's own count for the last request (the
  // measured baseline, anchored to the last shipped event's seq) + growth.
  long long occupancyFloor = -1;
  {
    cpu_probe::ScopeProbe probePlan("compaction_gate_plan");
    occupancyFloor = measuredOccupancyFloor(view);
  }
  long long total = 0;
  for (const auto& cm : view)
    total += nexus::estimateTokens(cm.content) +
             static_cast<int>(cm.role.size()) / 4 + 1;
  // THE CALIBRATION BASIS: the provider's measured count describes the WHOLE
  // shape, so the factor's denominator must be this raw whole-shape estimate
  // — never the shadowed span.
  const long long rawTotal = total;
  if (occupancyFloor > total) total = occupancyFloor;
  const long long ceiling = nexus::compactionCeiling(window, reserved);
  // THE FORCED PASS (/compact): the ceiling check is bypassed — the operator
  // pays the round-trip on purpose.
  if (!force && total < ceiling) return false;  // under the ceiling — ship as is

  // THE SPAN: the oldest conversation nodes, leaving the newest keepTokens
  // worth verbatim.
  const auto span = nexus::selectCompactionSpan(
      fold.nodes, nodeTokens, nodeRoles,
      nexus::compactionKeepTokens(window, reserved));
  if (span.empty()) return false;

  // THE SPAN'S TEXT (+ its cost): built BEFORE spending an attempt or a
  // blocking summarizer call.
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
  // THE PREVIOUS CHECKPOINT: the SURFACE carries it — the prior compaction's
  // replacement is a surface node, so the span's content already holds its
  // text and the summarizer consolidates it. The `compactions` table names
  // legacy row ids — reading it here would double-count the checkpoint.
  const std::string prev;
  long long before = nexus::checkpointTokensEstimate(prev);
  for (const auto& cm : spanMsgs) before += nexus::estimateTokens(cm.content);

  // THE MINIMUM-SUMMARIZE ECONOMY RULE: a couple of short lines cost more
  // latency than the context they free. /compact bypasses it (force).
  if (!nexus::summarizeWorthwhile(before, force)) {
    Logger::log("[compaction] skipped: the overflow is below the summarize "
                "threshold (" + std::to_string(before) + " < " +
                std::to_string(nexus::kMinSummarizeTokens) + " tokens)",
                Logger::INFO, "llama_client");
    return false;
  }

  // THE ATTEMPT CAP: a refused or failed compaction must not cost a blocking
  // summarizer round-trip on EVERY request of the turn.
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
  // consolidating update embeds the previous checkpoint.
  std::string summary;
  {
    cpu_probe::ScopeProbe probeSumm("compaction_gate_summarize");
    summary = compactedHistorySummary(sessionId, overflowMsgs, prev);
  }
  const long long after = nexus::checkpointTokensEstimate(summary);
  // The SHIPPED replacement carries the checkpoint framing — the fits check
  // and the gauge must count what actually ships, not the bare summary text.
  const long long replacementTokens =
      nexus::estimateTokens(nexus::checkpointMessage(summary));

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

  // THE COMPACTED SHAPE MUST FIT UNDER THE CEILING: a summary smaller than
  // its span can still be too big beside the verbatim tail. Refuse the pass
  // and keep the previous shape.
  const long long startSeq = span.front().seq;
  const long long endSeq = span.back().seq;
  long long tailTokens = 0;
  for (const auto& cm : view)
    if (cm.id > endSeq)
      tailTokens += nexus::estimateTokens(cm.content) +
                    static_cast<int>(cm.role.size()) / 4 + 1;
  if (!nexus::compactedShapeFits(replacementTokens, tailTokens, ceiling)) {
    Logger::log("[compaction] refused: the summary (" +
                    std::to_string(replacementTokens) + ") + the verbatim tail (" +
                    std::to_string(tailTokens) +
                    ") would still exceed the ceiling (" +
                    std::to_string(ceiling) + "); shipping the previous shape",
                Logger::WARN, "llama_client");
    if (auto info = infoSinkSnapshot())
      info("compaction skipped: the compacted shape would still exceed the "
           "context ceiling (keeping the previous context)");
    return false;
  }

  // THE COMMIT: the bracket + the REPLACEMENT. The replacement is a
  // user/message carrying the framed checkpoint and the range it shadows —
  // the fold splices that range out of the surface.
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

    // The replacement's payload: the surfaceOp FIRST (the fold's scanner
    // takes the first match) and in the REPLACE form.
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
  // calibration factor (the provider's count ÷ our estimate of the shape it
  // counted). BOTH SIDES OF THE RATIO DESCRIBE THE WHOLE SHAPE: the numerator
  // is the SHIPPED new shape — the framed replacement's content + its role
  // overhead + the verbatim tail — never the bare summary, which omits the
  // framing.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    promptMeasurement_ = PromptMeasurement();
    const long long rawNew = replacementTokens + tailTokens +
                             static_cast<int>(std::string("user").size()) / 4 + 1;
    usageTotals_.peakWindowTokens = std::max(
        nexus::calibratedOccupancy(rawNew, rawTotal, occupancyFloor), 1LL);
    // THE SNAPSHOT FOLLOWS THE GAUGE: the compaction lowered the peak, so the
    // durable snapshot must lower with it (a restart seeded the
    // PRE-compaction peak).
    persistUsageSnapshot(sessionId);
  }
  // THE USAGE PUBLISH (outside the lock scope): the compaction LOWERED the
  // peak, so the lane's gauge must drop with it.
  publishUsage_();
  // THE REBUILD lives in the REQUEST path: the forced path (/compact) has no
  // request to rebuild — the next request reads the new surface from the log.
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

  // THE REBUILD: the request's messages = the projection of the NEW surface.
  const auto newEvents = ctxManager_->getEvents(req.sessionIdSnap);
  const auto newFold = nexus::foldSession(newEvents);
  if (!newFold.ok) return true;  // the log advanced; the request keeps its shape
  const auto newProjected = nexus::projectSurface(newFold);
  // The system message is the request's FIRST entry — the CURRENT composed
  // prompt (the logged one is the session's record).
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
  // THE FORCED PASS (/compact): the same core — the ceiling is bypassed.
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

  // Rebuild: system + history (pruned) + live echo + prompt tail — the same
  // skeleton BuildingBody produced, minus the summary call.
  Json::Value rebuiltMessages;
  rebuiltMessages.append(req.messages[0]);  // the system entry, verbatim
  // Prune the middle band: anything between the system row and the most
  // recent assistant echo. The row ids ride along — a dropped message must
  // drop its id too, or the checkpoint covers the wrong rows.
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
  // Writer reused across envelope construction.
  Json::StreamWriterBuilder writerBuilder;
  writerBuilder["indentation"] = "";
  Json::CharReaderBuilder readerBuilder;

  // Validate the model's response against the response_format schema using
  // valijson when available, falling back to the structural check.
  auto isValidEnvelope = [&](const std::string& s) -> bool {
    return nexus::validateResponseAgainstSchema(s, req.responseFormatSnap);
  };

  // Steer drain: each steered line becomes a user-role message on
  // req.messages AND is persisted to the conversation db; the InfoSink echo
  // tells the UI it landed. `ids` (when given) rides along so the request's
  // row-id mapping stays aligned with the messages array. THE COALESCING:
  // CONSECUTIVE OPERATOR steers become ONE user message (the texts joined by
  // "\n\n"); a NOTICE (a settle notice) stays its own developer message and
  // BREAKS the operator run.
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
      // The NOTICE rides as a developer message in the typed log — the
      // environment speaking, not the operator.
      const char* role = g.notice ? "developer" : "user";
      Json::Value um;
      um["role"] = role;
      um["content"] = g.text;
      msgs.append(um);
      // The event — the log's record of the injection. The legacy
      // conversation_history row is no longer written.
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
        req.finalContent = nexus::envelopeOf("Error: curl_easy_init failed");
        return false;
      }
    }

    // First-entry setup: instantiate the per-request rotator, build the
    // system prompt + messages[]. On re-entry (after ToolCallPending or
    // NudgePending appended their turns) messages[] is already populated.
    if (!req.perRequestRotator) {
      // Seed at the GLOBAL rotator's current position: consecutive prompts
      // round-robin across the pool (the sync path honors this via
      // advanceForNextRequest).
      req.perRequestRotator = std::make_unique<ApiKeyRotator>(
          keyRotator_.keys(), keyRotator_.currentIndex());
      if (req.perRequestRotator->empty()) {
        req.phase = InflightPhase::Done;
        req.finalContent = nexus::envelopeOf("Error: no LLM providers configured");
        return false;
      }

      // ----- Build the system prompt with embedded tool vocab -------------
      // The sync path's config snapshot, rebuilt here: the LlamaClient globals
      // are off-limits on this path.
      Json::Value toolsJson = toolManager_->getToolsJson(/*includeAdmin=*/true);
      // NATIVE tools: the tools array rides the REQUEST; the server teaches
      // the model. The manual-envelope contract below (teaching + vocab text)
      // is manual-mode only — teaching envelope JSON to a native request
      // confuses the model into hand-writing the structure the transport
      // handles.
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
      // The log is the record: the messages come from the FOLDED SURFACE. The
      // legacy conversation_history fetch is the FALLBACK (a session with no
      // events yet), so a normal request does no legacy read at all.
      req.messages = Json::Value(Json::arrayValue);
      req.msgRowIds.clear();
      req.checkpointMsgIndex = -1;
      Json::Value systemMsg;
      systemMsg["role"] = "system";
      systemMsg["content"] = systemContent;
      req.messages.append(systemMsg);
      req.msgRowIds.push_back(0);  // the system message is not a db row
      // THE TURN'S FIRST EVENT: turn/start, then the system message (the
      // surface's node 0 — once per session), then the operator's prompt.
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

      // THE CONVERSATION: the FOLDED SURFACE — the log is the record. The
      // legacy history path is the FALLBACK.
      bool shipped = false;
      // THE PROJECTION (hoisted — the request-shape log reads the seed's
      // STRUCTURED descriptor from it).
      std::vector<nexus::ProjectedMessage> projected;
      {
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
          // The system node is the surface's node 0 — the request ships the
          // CURRENT composed system prompt.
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
        // NO LEGACY FALLBACK: the typed log IS the record — the legacy
        // conversation_history table is not a source anymore.
        //
        // A pre-log session keeps its legacy rows as a READ-ONLY ARCHIVE (they
        // are never deleted — the operator's data), but they are NOT the
        // model's context.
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
      // THE BUDGETED MEMORY INJECTION: the memory block rides the SYSTEM
      // prompt (outside the compacted span), so it must be BOUNDED (a TOKEN
      // budget) and RELEVANT (the distilled records are selected by
      // SIMILARITY to this turn's prompt, not by recency). It is composed
      // HERE, per request, because only the request path knows the query.
      // The operator's explicit facts come first.
      std::string memoryBlock;
      if (memoryInjection_ && ctxManager_ && !req.sessionIdSnap.empty()) {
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
      // THE REQUEST'S SHAPE, OBSERVABLE: the message count + the roles,
      // whether the SEED reached this request (its STRUCTURED descriptor),
      // and whether the memory block rode it. The child's context is the SEED
      // + the task — a copied history would show a large message count.
      //
      // IT LOGS UNCONDITIONALLY: the child's client carries no
      // ContextManager, so the old gate skipped the request — exactly the
      // request the operator wants to SEE.
      Logger::log("[request-shape] req=" + std::to_string(req.reqId) +
                      " session=" + req.sessionIdSnap + " " +
                      requestShapeSummary(req.messages, projected) + " memory=" +
                      (memoryBlock.empty()
                           ? std::string("none")
                           : std::to_string(memoryBlock.size()) + "B"),
                  Logger::DEBUG, "llama_client");
      // THE PROMPT'S EVENT: the log is the record — the legacy
      // conversation_history row is no longer written (the table stays the
      // backfill's source and a read-only archive).
      //
      // REAL-TIME durability: it lands before the first request goes out, so
      // an operator cancel mid-turn keeps everything the turn did.
      if (ctxManager_ && !req.sessionIdSnap.empty()) {
        Json::Value u;
        u["role"] = "user";
        u["message"]["content"] = req.fullPrompt;
        const long long promptSeq =
            appendEvent(req.sessionIdSnap, "user/message", surfacePayload(u));
        if (promptSeq > 0) {
          if (!req.msgRowIds.empty()) req.msgRowIds.back() = promptSeq;
          // THE ANCHOR (the measurement's base): the newest durable thing
          // this request ships — in the LOG's id space now (the seqs). A
          // stale anchor made the next gate's delta count the current turn's
          // rows AGAIN, so the occupancy inflated per tool round.
          req.promptAnchorRowId = promptSeq;
        }
      }

      // THE ORPHAN-STEER DRAIN: a steer that arrived BEFORE this request was
      // assembled must ride THIS request — not wait for the next step
      // boundary, where it would land after the model had already answered
      // the prompt it belongs with. Drained AFTER the prompt's event.
      drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);

      // Reset per-request tool-call + nudge state (on a fresh request these
      // are already zero, but reset is idempotent and self-documents).
      req.iteration = 0;
      req.nudgeCount = 0;
      req.nudged = false;
      req.content.clear();
      req.firstTurnRaw.clear();

      // SSE streaming on the async path: the owning SseState lives on the
      // InflightRequest (list-address-stable). streamRequest+sendStream gate
      // happens per-attempt inside buildAndStartAttempt; when the operator's
      // inference.stream is off the attempt ships non-streaming.
      if (req.cfgSnap.stream) {
        if (!req.sseOwner) {
          req.sseOwner = std::make_unique<SseState>();
          req.sseOwner->onText = &req.streamSinkSnap.onText;
          req.sseOwner->onReasoning = &req.streamSinkSnap.onReasoning;
        }
        req.sseState = req.sseOwner.get();
        req.streamRequest = true;
      }
    }  // end first-entry setup

    // THE COMPACTION GATE: the check runs BEFORE every request that ships a
    // prompt — here it covers the turn's first request AND every re-arm that
    // comes back through this phase (the nudge, the cancel drain, the steer
    // re-arm). A summarizer failure degrades to shipping the previous shape.
    compactIfNeeded(req);

    // THE REQUEST'S EVENTS: the step, the canonical envelope
    // (request/header) and the route (request/context). Log-only.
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
    // THIS attempt, not a verdict on the provider. Rotate exactly ONCE (the
    // abort is CURLE_OPERATION_TIMEDOUT with headers already received, so
    // code==200 here and without this intercept the request would fall into
    // the 200-OK path and emit a TRUNCATED reply as success). gotDone is the
    // mid-stream test: guard + streamRequest + non-null sseState.
    if (code == 200 && req.lastCurlRes == CURLE_OPERATION_TIMEDOUT &&
        req.streamRequest && req.sseState && !req.sseState->gotDone) {
      // Rotation budget available: rotate ONCE to the next provider (a
      // provider whose LB reliably idle-kills long streams must not bounce
      // the request around the pool forever).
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
          // Re-arm INLINE: the completion-pull caller re-adds the easy to
          // multi on `return true`. Setting phase=BuildingBody with
          // `return false` would PARK the request — the BuildingBody kick
          // only runs at the top of the next dispatch-loop iteration, and
          // the wait has no deadline budgeted for it, so with an empty multi
          // the worker strands the request on a wake that never comes.
          Provider p = req.perRequestRotator->currentProvider();
          buildAndStartAttempt(req, p);
          req.phase = InflightPhase::InflightHTTP;
          return true;  // caller re-adds to multi immediately
        }
      }
      // Budget spent (or pool exhausted): honest error, not a truncated
      // reply-as-success. The 200-OK path below would synthesize a body from
      // the PARTIAL fold — silent corruption.
      Logger::log("[async-http] zombie stream (req=" +
                      std::to_string(req.reqId) + " " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody) +
                      ") — no rotation left, bailing",
                  Logger::WARN, "llama_client");
      req.phase = InflightPhase::Done;
      req.finalContent = nexus::envelopeOf(
          "stream stalled (no data for " +
          std::to_string((req.sseState && req.sseState->stall.budgetMs > 0
                              ? req.sseState->stall.budgetMs
                              : 60000) / 1000) +
          "s); rotation budget spent");
      return false;
    }
    if (code == 0) {
      // OPERATOR CANCEL (Esc): the progress callback aborted the transfer on
      // purpose — emit a quiet, honest note, not a scary error envelope.
      if (isCancelRequested()) {
        Logger::log("[async-cancel] req=" + std::to_string(req.reqId) +
                        " aborted by operator",
                    Logger::INFO, "llama_client");
        // PENDING STEER DRAIN: a turn must never END with unconsumed steers.
        // A cancel with steers pending keeps the turn OPEN: drain them as the
        // next user messages and re-arm. A SECOND Esc (no pending steers)
        // closes the turn as before.
        if (steerPending() > 0) {
          const int n = drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);
          if (n > 0) {
            Logger::log("[async-cancel] req=" + std::to_string(req.reqId) +
                            " kept open: drained " + std::to_string(n) +
                            " pending steer(s); re-arming",
                        Logger::INFO, "llama_client");
            resetCancel();  // the operator's interrupt was consumed by the
                            // drain — a fresh request answers the steer.
            req.phase = InflightPhase::BuildingBody;
            return false;  // BuildingBody kick re-arms a fresh attempt
          }
        }
        req.phase = InflightPhase::Done;
        req.finalContent = nexus::envelopeOf("(turn interrupted)");
        return false;
      }
      // No response from server (CURL error / connection failure): a 0 code
      // means the transport itself failed (DNS, TLS, refused), not a rate
      // limit — bail with the error envelope.
      //
      // Log the structured diagnostic BEFORE the error envelope so the
      // operator can grep `[async-http]`. lastCurlRes carries the CURLcode.
      Logger::log("[async-http] CURL error: " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody));
      // Transient transport failures rotate through the pool (operator rule:
      // this error must not surface in the TUI on a hiccup). Pool-walk: keep
      // advancing while the rotator has providers left.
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
        // Pool exhausted: the retry driver bounds TOTAL attempts at 10 (our
        // sync path uses the same). Back off (the backoffFor5xx curve) and
        // retry the pool; the rotator resumes at index 0 with a fresh round.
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
      req.finalContent = nexus::envelopeOf("CURL error: request failed (no response from server)");
      return false;
    }
    if (code == 429 || code >= 500) {
      // Retryable failure — let ApiKeyRotator decide: rotate to next
      // provider immediately if the pool isn't exhausted, or signal
      // cooldown if it is. The hint is THIS attempt's Retry-After.
      auto retryAfterHint = ApiKeyRotator::parseRetryAfter(req.retryAfterThisAttempt);
      bool tryNext = req.perRequestRotator->onRateLimited(retryAfterHint);
      // Structured log for retryable HTTP failures: which provider returned
      // 429/5xx, what the Retry-After header said (if any), and whether the
      // rotator is advancing to the next provider vs parking on cooldown.
      std::string retryAfterStr = std::to_string(
          retryAfterHint.value_or(std::chrono::seconds(0)).count());
      Logger::log("[async-http] retryable " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody) +
                      " retry_after=" + retryAfterStr + "s" +
                      " disposition=" + (tryNext ? "rotate" : "cooldown"));

      // THE RETRY BUDGET: bound the wall clock + attempts BEFORE spending
      // another rotation or cooldown. Without it a provider answering
      // 429/5xx forever parks this request forever. The clock starts at the
      // FIRST retryable response.
      const auto retryNow = std::chrono::steady_clock::now();
      if (!req.retryBudgetStarted) {
        req.retryBudgetStarted = true;
        req.retryBudgetStart = retryNow;
      }
      ++req.retryableResponses;
      const auto retryElapsed = retryNow - req.retryBudgetStart;
      if (nexus::asyncRetryBudgetExhausted(req.retryableResponses,
                                           retryElapsed)) {
        const auto elapsedSecs = std::chrono::duration_cast<std::chrono::seconds>(
                                     retryElapsed)
                                     .count();
        Logger::log("[async-http] retry budget exhausted (attempts=" +
                        std::to_string(req.retryableResponses) + " over " +
                        std::to_string(elapsedSecs) + "s): " +
                        httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                             req.lastCurlRes, req.easy,
                                             req.responseBody),
                    Logger::WARN, "llama_client");
        req.phase = InflightPhase::Done;
        req.finalContent = nexus::envelopeOf(
            "Error: the provider kept answering 429/5xx past the retry budget "
            "(" + std::to_string(req.retryableResponses) + " attempts over " +
            std::to_string(elapsedSecs) +
            "s); the request was abandoned — try again in a moment");
        return false;  // completion-pull drains Done
      }

      if (tryNext) {
        // Pool not exhausted — rotate + re-arm immediately on the next
        // provider. We stay in the BuildingBody family: re-enter BuildingBody
        // (which skips the setup) and fire a fresh attempt.
        Provider next = req.perRequestRotator->currentProvider();
        buildAndStartAttempt(req, next);
        req.phase = InflightPhase::InflightHTTP;
        return true;  // caller adds to multi
      }
      // Pool exhausted — sleep Retry-After (if origin sent one) or stepped
      // fallback, then retry. The dispatch loop's retry-backoff sweep calls
      // stepInflight again when retryReadyAt elapses (it stays at
      // AwaitingRetryBackoff until then). When the origin did NOT send
      // Retry-After, use backoffFor429(req.rateLimitedAttempts++).
      std::chrono::milliseconds waitMs;
      if (retryAfterHint) {
        auto waitSecs = req.perRequestRotator->currentRetryAfter(*retryAfterHint);
        waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitSecs);
      } else {
        waitMs = backoffFor429(req.rateLimitedAttempts++);
      }
      // A wait that would CROSS the budget deadline must not be slept: the
      // request would wake up only to fail, burning the operator's time for
      // nothing. Clamp to the remaining budget (the check on wake-up then
      // fires with the honest envelope).
      const auto remaining = (req.retryBudgetStart +
                              nexus::kAsyncRetryBudget) -
                             std::chrono::steady_clock::now();
      if (remaining <= std::chrono::steady_clock::duration::zero()) {
        waitMs = std::chrono::milliseconds(0);
      } else {
        const auto remainingMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
        if (waitMs > remainingMs) waitMs = remainingMs;
      }
      req.retryReadyAt = std::chrono::steady_clock::now() + waitMs;
      req.phase = InflightPhase::AwaitingRetryBackoff;
      return false;  // no immediate re-add
    }
    if (code != 200) {
      // Non-200, non-retryable (4xx other than 429). Bail with envelope.
      // Log the structured diagnostic — auth-class failures (401/403) are not
      // handled by ApiKeyRotator and the operator needs the response body to
      // diagnose. The `hard-bail` disposition tag distinguishes it.
      Logger::log("[async-http] hard-bail " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           !req.responseBody.empty()
                                               ? req.responseBody
                                               : (req.sseState
                                                      ? req.sseState->rawHead
                                                      : std::string())));
      // 400-with-context-overflow: one deterministic salvage attempt (the
      // pruner) then a re-arm; never loop.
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
      req.finalContent = nexus::envelopeOf("HTTP error: " + std::to_string(code));
      return false;
    }

    // A 200 ends the retry STORM: the budget bounds CONTINUOUS 429/5xx
    // effort, not the request's total lifetime (a long tool loop with
    // occasional rate limits must not add up to a false abandonment).
    req.retryBudgetStarted = false;
    req.retryableResponses = 0;

    // 200 OK — if this attempt streamed over SSE, fold the adapter's
    // trailing frame and synthesize the non-streaming-shaped body so the
    // ParsingReply path is byte-identical either way. On shape rejection
    // retry ONCE in plain mode; after that this request stays plain
    // (sseFallbackDone), because the sync path's per-iteration re-stream
    // only re-pays a known-bad endpoint.
    if (req.streamRequest) {
      SseState* s = req.sseState;
      const bool sseEngaged = s && s->adapter;
      if (sseEngaged) {
        char* ct = nullptr;
        curl_easy_getinfo(req.easy, CURLINFO_CONTENT_TYPE, &ct);
        const nexus::SseFinish fin =
            nexus::finishSseAttempt(*s, ct ? ct : "");
        const bool usable = !fin.hardFail && fin.adapterAccepts;
        if (usable) {
          req.responseBody = fin.body;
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
    // 200 OK — record the usage, then parse the envelope.
    {
      Json::Value root;
      if (parseJsonObject(req.responseBody, root)) {
        // The anchor + session + model record the MEASURED baseline for the
        // next turn's compaction floor.
        noteUsage_(root, req.promptAnchorRowId, req.sessionIdSnap,
                   req.cfgSnap.model);
      }
    }
    req.phase = InflightPhase::ParsingReply;
    // Fall through to ParsingReply in this same call — recurse once so it
    // runs in-stride rather than paying an extra poll.
    return stepInflight(req);
  }

  // ============================================================
  // ParsingReply — interpret the just-completed HTTP body.
  // ============================================================

    // === Salvage pruning for ContextExceeded ====
    // A provider-side 400 "context length exceeded" becomes a single EXTRA
    // attempt with pruned history — deterministic tool-result pruning, no
    // LLM call (a recovery must never block on the model that just failed).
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
      req.content = nexus::envelopeOf("Error: empty choices in response");
      req.phase = InflightPhase::Done;
      return false;
    }
    Json::Value message = root["choices"][0]["message"];
    std::string contentStr = message.get("content", "").asString();

    // Auto-continue on token-limit clipping (finish_reason=="length"): the
    // reply was cut mid-flight, possibly mid-envelope. Echo the RAW partial
    // back as the assistant message + a "continue exactly where you stopped"
    // nudge, re-arm, and concatenate the next slice. Bounded: 3 continuations.
    {
      const Json::Value fr =
          root["choices"][0].get("finish_reason", Json::Value());
      const std::string finishReason =
          fr.isString() ? fr.asString() : std::string();
      // No-terminal = the stream was cut before [DONE]: the envelope may
      // parse but be incomplete. Same continue path as finish_reason=length.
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
        // THE CONTINUATION'S EVENTS: the clipped reply and the nudge that
        // continues it — the in-turn exchanges live in the log too.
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
        // THE COMPACTION GATE: the continuation is a request like any other —
        // the check runs before it.
        compactIfNeeded(req);
        // INLINE re-arm: `BuildingBody + return false` strands the request —
        // the kick only runs at the top of the next dispatch iteration and
        // the wait has no deadline for an empty multi. Mirror the
        // AwaitingRetryBackoff exit: build the attempt HERE.
        Provider p2 = req.perRequestRotator->currentProvider();
        buildAndStartAttempt(req, p2);
        req.phase = InflightPhase::InflightHTTP;
        return true;  // caller re-adds to multi immediately
      }
      // Budget-exhausted cut: surface the TRUE cause honestly — Info row +
      // WARN log — then fall through to the join below so the cut text still
      // ships as the reply (cut text is REAL content, never replaced by an
      // error envelope).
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

    // DIAGNOSTIC: log the raw model output BEFORE any parsing — the raw
    // shape tells us whether the model honored response_format.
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

    // Try parsing contentStr as the strict envelope {messages, tool_calls};
    // parseJsonObject enforces the OBJECT contract. NATIVE-MODE EXCLUSION:
    // when the request shipped native tools, the manual envelope does NOT
    // exist on this transport — parsing or salvaging envelope-shaped content
    // teaches the model the leak "works". In native mode it goes to the
    // NUDGE, never to the salvage.
    const bool nativeTransport =
        req.perRequestRotator->currentProvider().sendNativeTools &&
        req.tools.isArray() && !req.tools.empty();
    Json::Value envelope;
    bool envelopeParsed = false;
    if (!nativeTransport) {
      envelopeParsed = parseJsonObject(contentStr, envelope);
      if (!envelopeParsed && !contentStr.empty()) {
        // Salvage pass for unescaped-arguments emissions.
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

    // Tool-call path: non-empty tool_calls (inside the envelope or as native
    // message.tool_calls).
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
      // No tool calls — final reply or prose/empty. isValidEnvelope decides
      // whether we forward or nudge.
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
      // fallback WARN to correlate pre/post-nudge output.
      if (!req.nudged) {
        req.firstTurnRaw = contentStr;
      }

      // NATIVE mode: the serving attempt shipped tools + tool_choice and
      // suppressed the envelope response_format — prose IS the final reply.
      // Wrap into the internal envelope (shared helper) and ship; the manual
      // validation/nudge machinery never runs. THE STRUCTURAL GATE: on the
      // native transport the reply channel is PROSE — a final reply NEVER
      // OPENS WITH '{'. Any brace-rooted content is a tool-call emission in
      // some dialect, complete or truncated; the nudge loop teaches the
      // native mechanism.
      const bool nativeFinal =
          req.perRequestRotator->currentProvider().sendNativeTools &&
          req.tools.isArray() && !req.tools.empty() && !contentStr.empty() &&
          !opensWithBrace(contentStr);
      if (nativeFinal) {
        Logger::log("[llm-branch] native final reply (prose, len=" +
                        std::to_string(contentStr.size()) + ")",
                    Logger::DEBUG, "llama_client");
        req.content = nexus::envelopeOf(contentStr);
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
      // goes to the NUDGE, never to the isValidEnvelope path.
      if (!nativeTransport && isValidEnvelope(req.content)) {
        // Round-robin across prompts (qt-irc contract): this prompt
        // SUCCEEDED — the next one starts on the next provider.
        keyRotator_.advanceForNextRequest();
        Logger::log("[rr] prompt succeeded — advancing to provider index " +
                        std::to_string(keyRotator_.currentIndex()),
                    Logger::INFO, "llama_client");
        // Steer-at-turn-close: a Ctrl+S that arrived while the FINAL request
        // was in flight must NOT strand the text until the next turn. Echo
        // the just-finished reply into messages + persist the steers.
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
    // THE NUDGE STREAK RESETS ON RECOVERY: the nudge budget measures
    // CONSECUTIVE malformed replies, not the turn total — a model that
    // recovers by emitting a proper native `message.tool_calls` has broken
    // the streak, so the next slip starts a fresh budget.
    req.nudgeCount = 0;
    // Carry toolCallsArray through the phase transition by re-parsing from
    // req.content in ToolCallPending (the envelope with tool_calls is there).
    req.phase = InflightPhase::ToolCallPending;
    return stepInflight(req);
  }

  // ============================================================
  // ToolCallPending — execute tool_calls[] from the last reply.
  // ============================================================
  case InflightPhase::ToolCallPending: {
    // Reparse the envelope from req.content to recover tool_calls[] + the
    // synthetic envelope string for the assistant echo.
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

    // Bounded by MAX_TOOL_ITERATIONS.
    const int MAX_TOOL_ITERATIONS = 64;
    req.iteration++;
    if (req.iteration > MAX_TOOL_ITERATIONS) {
      req.phase = InflightPhase::Done;
      req.finalContent = nexus::envelopeOf(
          "Error: tool-call loop exhausted maximum iterations (" +
          std::to_string(MAX_TOOL_ITERATIONS) + ")");
      return false;
    }

    // Pre-tool-call feedback: emit for ALL tool-turn envelopes — the UI's
    // ReplyChunk handler OVERWRITES the live-stream row when
    // liveConsumed=false (one display, positioned above the tool rows), and
    // appends when the live row is already consumed.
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

    // Execute the round's tool calls (P3: two-pass with subagent GROUPING).
    // Pass 1: structural-parse every entry up front. Pass 2a: non-subagent
    // calls execute sequentially IN ENVELOPE ORDER; pass 2b: >= 2 subagent
    // calls run as ONE SubagentRunner::runParallel wave.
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
          toolSink({/*start=*/true, tool_name, preview, "", 0, 0, false,
                    /*jobId=*/"", /*callId=*/call.id});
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
          // JSON-valid bounding (see boundedResultPreview): the UI re-parses
          // the envelope — a mid-JSON byte cap degrades the row to a raw dump.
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
                    backgroundJobIdOf(tool_result), /*callId=*/call.id});
        }
      }
      return std::make_pair(tool_name + (tool_id.empty() ? "" :
                    " (id=" + tool_id + ")"), tool_result);
    };

    Json::Value resultsMsg;
    resultsMsg["role"] = "user";
    std::string resultsBody;

    // THE ROUND'S EVENTS: the assistant's reply — its content is a BLOCK
    // ARRAY (the text + one tool-call block per call) — and one tool/call
    // per requested call (log-only).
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
        // The NATIVE tool-call shape (the provider's): the projection passes
        // it through to the request unchanged.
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
        // Malformed entries emit "(unparsed)" start/end gutter rows — an
        // intentional UI parity change: a rejected call deserves a visible
        // tombstone, not a silent drop.
        label = "(unparsed)";
        tool_result = "Error: malformed tool call rejected: " + e.err +
                      ". Re-emit the tool_calls entry as "
                      "{\"id\":\"call_1\",\"name\":\"<tool>\","
                      "\"arguments\":\"{...}\"}";
        auto toolSink = toolEventSinkSnapshot();
        if (toolSink)
          toolSink({true, label, "", "", 0, 0, false, "",
                    /*callId=*/e.call.id});
        if (toolSink)
          toolSink({false, label, "", tool_result, tool_result.size(), 0, true,
                    "", /*callId=*/e.call.id});
      } else {
        std::tie(label, tool_result) = runOneCall(e.call, std::string(), e.idx);
      }
      appendToolResult(e.call.id, e.call.name, tool_result);
      if (!resultsBody.empty()) resultsBody += "\n";
      resultsBody += "Tool result for " + label + ": " + tool_result;
    }

    // Pass 2b: the subagent wave.
    if (!subagentEntries.empty()) {
      // The grouped path bypasses the per-call callable gate — apply the SAME
      // manifest gate here: a hallucinated subagent call (the tool curated
      // out of the surface) must NOT spawn children.
      const bool subagentCallable =
          subagentRunner_ != nullptr &&
          (toolManager_->getTool("subagent") != nullptr ||
           toolManager_->isToolLoaded("subagent"));
      if (subagentEntries.size() >= 2 && subagentCallable) {
        std::vector<nexus::SubagentRunner::ChildRequest> children;
        for (auto* e : subagentEntries) {
          nexus::SubagentRunner::ChildRequest cr;
          cr.callId = e->call.id;
          // Argument validation parity with the plugin: its instructive
          // rejection beats the runner's opaque begin failure.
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
                                  cr.description, "", 0, 0, false, "",
                                  /*callId=*/cr.callId});
        std::map<std::string, std::string> byId;
        std::vector<nexus::SubagentRunner::ChildRequest> dispatch;
        std::vector<nexus::SubagentRunner::ChildRequest> background;
        for (auto& cr : children) {
          if (cr.prompt.empty()) {
            byId[cr.callId] =
                "Error: subagent requires non-empty 'description' and "
                "'prompt' parameters";
          } else if (cr.background) {
            // BACKGROUND spawn: the child is registered and driven by the
            // registry's pump — the tool result returns IMMEDIATELY and the
            // child settles later as a notice.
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
          const auto bgResults =
              subagentRunner_->runBackground(background, bgErr);
          if (bgResults.empty()) {
            // THE WHOLE-GROUP REFUSAL: every background call keeps today's
            // error body.
            const std::string body =
                "Error: background subagent refused: " + bgErr;
            for (auto& cr : background) byId[cr.callId] = body;
          } else {
            // EACH CALL ITS OWN BODY: the launch body names THAT child (its
            // description + its session).
            for (auto& r : bgResults) byId[r.callId] = r.body;
          }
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
                      body.rfind("Error", 0) == 0, "",
                      /*callId=*/e->call.id});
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
    // + the user tool-results message.
    //
    // === body-size safety cap (bad_alloc defense) ===
    // A pathological tool-call loop can grow req.messages unboundedly: each
    // iteration appends the raw envelope JSON (which may include a tool_calls
    // array with multi-KB arguments) and the tool results message (which
    // echoes those args + adds the tool output). We measure the candidate
    // body AFTER appending; if it exceeds the cap we DON'T attempt the next
    // HTTP flight — instead we synthesize a final envelope telling the
    // operator the loop was capped. The messages array stays at its
    // pre-append size on the cap branch, so no giant assistant echo leaks
    // past the abort.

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

    // REAL-TIME durability: the completed tool round is durable the moment it
    // lands — the LOG's events carry it (the assistant/message + one
    // tool/result per call). The legacy conversation_history rows are no
    // longer written.
    //
    // The in-memory messages name the round's events: the id mapping stays
    // index-aligned with `messages`.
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

    // THE COMPACTION GATE — before EVERY request that ships a prompt: the
    // tool round is a request like any other, and a long tool round used to
    // run the context past the window with the trigger still unevaluated.
    compactIfNeeded(req);

    // Steer step-boundary: Ctrl+S that arrived during tool execution lands
    // HERE — after the tool-batch results are in `messages`, before the next
    // HTTP attempt is built.
    drainSteers(req.messages, &req.msgRowIds, &req.promptAnchorRowId);

    // Estimate serialized size cheaply via Json::writeString on a throwaway
    // writer — O(body-size) per iteration, but the loop is bounded to
    // MAX_TOOL_ITERATIONS and ToolCallPending only fires per iter.
    //
    // The 2 MB ceiling admits a single ~500 KB DB dump plus several secondary
    // tool iterations while bounding pathological runaway loops at
    // 4 × 2 MB = 8 MB heap pressure under kMaxInflight=4. The
    // MAX_TOOL_ITERATIONS=64 outer bound remains the primary runaway defense;
    // the body-size cap is the secondary bad_alloc guard.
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
        req.finalContent = nexus::envelopeOf(
            "Error: tool-call loop body-size cap exceeded (" +
            std::to_string(projected.size()) + " > " +
            std::to_string(kMessagesBodyCap) + "); too much tool I/O for one turn");
        return false;
      }
    }

    // Re-arm via BuildingBody (which skips setup since perRequestRotator +
    // messages are already populated). Fire a fresh HTTP attempt on the same
    // provider — tool iterations don't rotate unless THIS attempt 429s.
    Provider p = req.perRequestRotator->currentProvider();
    buildAndStartAttempt(req, p);
    req.phase = InflightPhase::InflightHTTP;
    return true;  // caller adds to multi
  }

  // ============================================================
  // NudgePending — malformed envelope; nudge up to maxRetries=2.
  // ============================================================
  case InflightPhase::NudgePending: {
    // Native-mode leaks need more correction rounds than the manual path.
    const int maxRetries = 8;
    if (req.nudgeCount >= maxRetries) {
      // Synth-fallback: wrap raw text in a minimal envelope + WARN log. Uses
      // req.firstTurnRaw so the WARN correlates pre-nudge vs post-nudge output.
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
        /// NATIVE + brace-rooted exhaustion: the model repeatedly wrote its
        /// tool-call habit as text and never recovered. Shipping the raw
        /// garbage as the answer is worse than the honest error (the
        /// structural gate is one character rule, no key-guessing).
        if (req.perRequestRotator->currentProvider().sendNativeTools &&
            req.tools.isArray() && !req.tools.empty() &&
            opensWithBrace(rawForEnvelope)) {
          /// NEVER CLOSE ON AN UNCONSUMED STEER: the interrupt and clean-close
          /// sites all drain; this abort path dropped the steer instead. Drain
          /// exactly like the sibling close sites: pending steers become the
          /// next user messages and the turn re-arms with a fresh nudge budget.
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
          req.finalContent = nexus::envelopeOf(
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
      req.finalContent = nexus::envelopeOf(rawForEnvelope);
      req.phase = InflightPhase::Done;
      return false;
    }

    // Build the tailored nudge message. Classify the trigger so the model
    // gets a specific correction.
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
        /// NATIVE-MODE EXCLUSION: the envelope does not exist on the native
        /// transport — empty_msg there is another tool-call retry-intent, and
        /// the native nudge below teaches the native mechanism instead.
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

    // DIAGNOSTIC: log the trigger.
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

    // Append assistant echo + the nudge user turn.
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
    // THE NUDGE'S EVENTS: the malformed reply and the nudge that asks for a
    // proper one — the in-turn exchanges live in the log too.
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

    // THE COMPACTION GATE: the nudge ships the conversation, so the check
    // runs before it.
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
    // Called by the dispatch loop when retryReadyAt <= now. Re-arm a fresh
    // HTTP attempt on the new (rotated) provider.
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
// callback, and persists the user + assistant rows to ctxManager.
void LlamaClient::emitReplyAndLog(
    InflightRequest& req,
    std::function<void(const std::string& message)> emit) {
  if (req.finalContent.empty()) {
    Logger::log("Empty response for session=" + req.sessionIdSnap,
                Logger::DEBUG, "llama_client");
    return;
  }

  // Parse the envelope; send each messages[].message to the reply sink. If
  // no sink is registered, skip the emit but still persist the row.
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

  // Persist the FINAL assistant row (REAL-TIME history): the user prompt +
  // every completed tool round now write when they happen, so this block
  // writes ONLY the final assistant message.
  if (!req.skipLLMInternalLog && ctxManager_ && !req.sessionIdSnap.empty()) {
    // THE TURN'S LAST EVENTS: the assistant's final message (the surface's
    // assistant/message) and the turn/end. The log is the record. The content
    // is the readable text, not the raw envelope JSON.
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
// One turn per instance, driven by the caller's thread. No mailbox admission
// anywhere on this path — the caller's thread-local mailbox is never read.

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

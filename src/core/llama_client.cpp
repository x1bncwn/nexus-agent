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
#include "core/history_message.h"
#include "core/reply_parse.h"
#include "core/tool_output.h"
#include "response_schema.h"
#include "sse_state.h"
#include "length_cut.h"
#include "raw_generate.h"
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
#include <iterator>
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
  // THE WORKER'S HOT PATH (the probe's breakdown, 2026-12-03): the SSE
  // PARSE (the adapter's frame split + JSON) and the FOLD (the state
  // accumulation + the UI hand-off) are the two costs that scale with the
  // STREAMED BYTES ✓ — the per-core-reactor question needs them separated
  // from the request build, the reply parse, and the tool exec ✓.
  // Zero-cost when the probe is off ✓ (cpu_probe::ScopeProbe ✓).
  {
    cpu_probe::ScopeProbe probeFeed("sse_feed");
    if (!s->adapter->feed(ptr, n, events)) {
      s->hardFail = true;  // caller's post-flight check triggers the fallback
      return 0;            // abort transfer
    }
  }
  {
    cpu_probe::ScopeProbe probeFold("sse_fold");
    for (const auto& e : events) foldSseEvent(*s, e);
  }
  return n;
}

/// Catalog provider id for this configuration: the first provider block's
/// explicit `catalog_provider`, else its `name`. Empty = global-only lookup.
static std::string catalogProviderFor(const nexus::LlamaConfig& cfg) {
  // The GENERAL pool only — a role-reserved provider (e.g. distill) sitting
  // first in the config must not scope the CHAT catalog resolution (the
  // 2026-12-22 D3; the rotation is generalProviderPool, so the catalog that
  // resolves the chat model's window must be too).
  for (const auto& p : nexus::generalProviderPool(cfg.providers)) {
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
  const std::string text((std::istreambuf_iterator<char>(file)),
                         std::istreambuf_iterator<char>());
  rapidjson::Document schema;
  std::string errs;
  if (!parseJson(text, schema, &errs) || !schema.IsObject()) {
    Logger::log("JSON parse error: " +
                    (errs.empty() ? std::string("root is not an object")
                                  : errs),
                Logger::ERROR, "llama_client");
    return false;
  }
  const std::string name = getString(schema, "name");
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // Document is move-only: CopyFrom is the deep copy into the map's slot.
    schemas_[name].CopyFrom(schema, schemas_[name].GetAllocator());
  }
  Logger::log("Loaded schema: " + name, Logger::INFO, "llama_client");
  return true;
}

void LlamaClient::applySchema(const std::string& schemaName) {
  // Snapshot the schema under the lock, then apply fields. We don't hold the
  // lock across setSystemPrompt (which takes it itself — non-recursive mutex).
  rapidjson::Document schema;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = schemas_.find(schemaName);
    if (it == schemas_.end()) {
      Logger::log("Schema not found: " + schemaName, Logger::ERROR, "llama_client");
      return;
    }
    // Snapshot under the lock: the map's entry must not be read after the
    // lock is released (a reload could replace it).
    schema.CopyFrom(it->second, schema.GetAllocator());
  }
  if (schema.IsObject() && schema.HasMember("system_prompt") &&
      schema["system_prompt"].IsString()) {
    setSystemPrompt(getString(schema, "system_prompt"));
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (schema.IsObject() && schema.HasMember("response_format")) {
      responseFormat_.CopyFrom(schema["response_format"],
                               responseFormat_.GetAllocator());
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

void LlamaClient::setCompactionSink(CompactionSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  compactionSink_ = std::move(sink);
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

LlamaClient::CompactionSink LlamaClient::compactionSinkSnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return compactionSink_;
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

  // Backfill config_.model from the GENERAL pool's head when it's still
  // empty — the flat field arrives empty unless the config set
  // `inference.model` alongside provider entries. A role-reserved provider
  // first in config must NOT seed the chat model (the 2026-12-22 D-class at
  // the flat-model seam; config.cpp's load-time backfill mirrors this —
  // both read chatPoolHead).
  if (config_.model.empty()) {
    if (const nexus::Provider* head = nexus::chatPoolHead(config_.providers);
        head != nullptr && !head->model.empty()) {
      config_.model = head->model;
    }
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
        nexus::generalProviderPool(config_.providers),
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

void LlamaClient::resetContextGauge() {
  std::lock_guard<std::mutex> lock(mutex_);
  // THE MEASURED BASELINE DIES WITH THE SHAPE: a new session or model counts
  // the same history differently, so the previous prompt count describes
  // neither the compaction trigger's floor nor the gauge.
  promptMeasurement_ = PromptMeasurement();
  // opencode parity: the gauge is the LAST response's occupancy. A different
  // shape has no measurement yet; the next response re-establishes it. (The
  // session path seeds this from the persisted snapshot immediately after.)
  usageTotals_.lastInputTokens = 0;
  usageTotals_.lastOutputTokens = 0;
  usageTotals_.lastCacheReadTokens = 0;
  usageTotals_.lastPromptTokens = 0;
  usageTotals_.lastContextTokens = 0;
}

void LlamaClient::setCatalogResolver(CatalogResolver resolver) {
  // INIT-TIME-ONLY by contract (see catalogResolver_'s doc): the swap is
  // not atomic and setModel reads the hook outside mutex_.
  catalogResolver_ = std::move(resolver);
}

bool LlamaClient::tryLockMutexForTest() { return mutex_.try_lock(); }

void LlamaClient::unlockMutexForTest() { mutex_.unlock(); }

void LlamaClient::setModel(const std::string& model) {
  // PHASE 1 — under the lock: install the model + reset the gauge state
  // (the same resets as before). The BLOCKING work (the catalog resolve)
  // is NOT here anymore — see phase 2 (the 2026-12-15 audit, P1 #3: the
  // picker calls this on the UI thread; the old lock scope froze the UI
  // for the fetch's duration and starved the worker's usage writes).
  {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.model = model;
    // POOL-SCOPED (the operator, 2026-12-24: "if we update model via picker
    // it should not apply to distill or other roles, they should have their
    // own config"): the picker sets the CHAT model — only the GENERAL-pool
    // providers ("" / "assistant") follow it. Role-RESERVED providers (the
    // distiller etc.) keep their own model / `role_models` default; the
    // picker never clobbers them. (The old shape clobbered every provider's
    // model, silently re-pointing the distiller at the chat model.)
    for (auto& p : config_.providers)
      if (nexus::isGeneralPoolRole(p.role)) p.model = model;
    // THE GAUGE PERSISTS across a model switch (the operator, 2026-12-24:
    // "picking a new model should not reset context occupancy … it should
    // just be there"). The conversation is the SAME history; zeroing the
    // gauge both misreports the context (it is still there — the bar would
    // read 0%) and DISARMS the compaction trigger, which compares the
    // occupancy against the NEW window (the old count against the new window
    // is the safe comparison; a zeroed gauge defers compaction and the next
    // request can blow past a smaller window). The last response's occupancy
    // stays until the next response re-measures under the new model.
    //
    // promptMeasurement_ IS reset: it is the compaction trigger's MEASURED
    // prompt-token count, which is tokenizer-specific — a measurement taken
    // under the old model is invalid for the new one, so the trigger falls
    // back to its estimate until the next response re-measures. (The
    // trigger's model check also rejects a stale-model measurement; the
    // reset just keeps the state clean.)
    promptMeasurement_ = PromptMeasurement();
    // Snapshot what the resolution needs; the pool floor can CHANGE in the
    // gap (a concurrent setModel for another model), so the re-check in
    // phase 3 re-snapshots instead of trusting this copy.
  }
  const std::string catalogProvider = catalogProviderFor(config_);

  // PHASE 2 — NO LOCK: the resolver may block (a models.dev refresh on a
  // catalog miss). The member read is safe by the seam's init-time-only
  // contract; an absent hook (production before any setter call) uses the
  // default static resolver.
  const long long cat = catalogResolver_
                            ? catalogResolver_(model, catalogProvider)
                            : resolveCatalogForModel(model, catalogProvider);

  // PHASE 3 — under the lock again: install the resolved window UNLESS the
  // model moved underneath us (a concurrent setModel(B) completed while
  // this call resolved A — A's stale install must not clobber B: the model
  // check IS the install gate).
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_.model != model) {
      Logger::log("[catalog] dropped the stale resolution for model=" +
                      model + " — the model moved to " + config_.model +
                      " while the resolver ran",
                  Logger::INFO, "llama_client");
      if (!config_.providers.empty()) rebuildKeyPool();
      return;
    }
    const std::string where = "provider=" +
                              (catalogProvider.empty()
                                   ? std::string("<none>")
                                   : catalogProvider) +
                              " model=" + model;
    const nexus::ContextWindow win = nexus::resolveContextWindow(
        nexus::generalProviderPool(config_.providers),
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
                      (cat > 0 ? std::to_string(cat) : std::string("n/a")) +
                      ")",
                  Logger::INFO, "llama_client");
    } else {
      Logger::log("[catalog] UNKNOWN " + where +
                      ": context window unresolved; set a provider block's "
                      "max_context_tokens or inference.max_context_tokens",
                  Logger::WARN, "llama_client");
    }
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
  rapidjson::Document r;
  if (!parseJson(result, r) || !r.IsObject()) {
    return result.substr(0, cap);
  }
  for (int guard = 0; guard < 8; ++guard) {
    std::string s = serializeJson(r);
    if (s.size() <= cap) return s;
    // The largest trimmable STRING member (top level only — the envelope's
    // payload fields live there).
    const char* largest = nullptr;
    std::size_t largestLen = 0;
    for (auto it = r.MemberBegin(); it != r.MemberEnd(); ++it) {
      if (it->value.IsString() && it->value.GetStringLength() > largestLen) {
        largest = it->name.GetString();
        largestLen = it->value.GetStringLength();
      }
    }
    if (largestLen == 0) return s;  // nothing trimmable left
    const std::size_t over = s.size() - cap;
    const std::size_t keep =
        largestLen > over + 64 ? largestLen - over - 64 : 0;
    auto it = r.FindMember(largest);
    const std::string trimmed =
        std::string(it->value.GetString(), it->value.GetStringLength())
            .substr(0, keep) +
        "…";
    it->value.SetString(trimmed.c_str(),
                        static_cast<rapidjson::SizeType>(trimmed.size()),
                        r.GetAllocator());
  }
  return serializeJson(r);
}
}  // namespace

namespace {
// curl header callback: captures the 429/5xx-relevant response headers into
// the `nexus::RetryHeaderCapture` pointed to by `userptr` — "Retry-After:"
// AND "X-RateLimit-Reset:" (the operator's OpenRouter finding, 2026-12-22:
// OpenRouter sends the RESET header, NOT Retry-After, on free-model/daily
// limits; the engine now honors both in the docs' order). Both matches are
// case-insensitive; every other header passes through unchanged.
size_t retryAfterHeaderCallback(char* buffer, size_t size, size_t nitems, void* userptr) {
  const size_t len = size * nitems;
  auto* out = static_cast<nexus::RetryHeaderCapture*>(userptr);
  if (!out || len == 0) return len;

  static const char kRetryAfter[] = "retry-after:";
  static const char kRateLimitReset[] = "x-ratelimit-reset:";
  std::string* target = nullptr;
  size_t prefixLen = 0;
  if (len >= sizeof(kRetryAfter) - 1) {
    const size_t n = sizeof(kRetryAfter) - 1;
    bool m = true;
    for (size_t i = 0; i < n; ++i) {
      if (std::tolower(static_cast<unsigned char>(buffer[i])) != kRetryAfter[i]) { m = false; break; }
    }
    if (m) { target = &out->retryAfter; prefixLen = n; }
  }
  if (!target && len >= sizeof(kRateLimitReset) - 1) {
    const size_t n = sizeof(kRateLimitReset) - 1;
    bool m = true;
    for (size_t i = 0; i < n; ++i) {
      if (std::tolower(static_cast<unsigned char>(buffer[i])) != kRateLimitReset[i]) { m = false; break; }
    }
    if (m) { target = &out->rateLimitResetMs; prefixLen = n; }
  }
  if (!target) return len;  // some other header — pass through unchanged.

  // Value = everything after the colon up to (and excluding) the newline.
  const char* start = buffer + prefixLen;
  const char* end = buffer + len;
  // Strip leading whitespace.
  while (start < end && (*start == ' ' || *start == '\t')) ++start;
  // Strip trailing CR/LF (and any whitespace the server left).
  while (end > start && (end[-1] == '\r' || end[-1] == '\n' ||
                         end[-1] == ' ' || end[-1] == '\t')) {
    --end;
  }
  target->assign(start, static_cast<std::size_t>(end - start));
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
  rapidjson::Document request;
  {
    // THE REQUEST BUILD (the probe's breakdown, 2026-12-03): the body
    // ASSEMBLY — the messages + the tools array + the envelope shape.
    // It scales with the PROMPT size, not with the streamed bytes ✓, so
    // the per-core-reactor question needs it measured separately ✓.
    cpu_probe::ScopeProbe probeBuild("req_build");
    request = buildRequestBody(provider, req.messages, req.tools,
                                req.responseFormatSnap, req.sendToolChoice,
                                wantStream,
                                // THE TOOL-FREE FINAL STEP ✓ — the cap was
                                // reached ✓ → no catalog, no tool_choice ✓.
                                req.finalStepNoTools);
  }
  // The body is serialized BEFORE the clamp: the clamp's prompt estimate is
  // the request's REAL wire occupancy (2026-12-11). The old estimate summed
  // only the message `content` strings (+ the tools array), so it missed
  // every assistant message's tool_calls arguments — a measured 13% gap
  // (estimate 113,105 vs the provider's 127,756 for the same request), SIX
  // TIMES the clamp's 2048-token margin. The clamp then granted an output
  // budget ~12,500 tokens larger than the window allowed, and NIM rejects
  // that with HTTP 400 "context_length".
  std::string body;
  {
    // THE BODY SERIALIZATION (the probe's breakdown, 2026-12-03): the
    // JSON WRITE of the assembled request — the second half of the build
    // cost (the first half is the assembly ✓).
    cpu_probe::ScopeProbe probeSer("req_serialize");
    body = nexus::serializeRequestBody(request);
  }
  // Output-budget clamp: max_tokens is the OUTPUT budget, but a config that
  // sets it equal to the model's CONTEXT window makes every request exceed
  // that window (the prompt tokens ride ON TOP of max_tokens). The window is
  // resolved at runtime, so clamp here — where both numbers are known.
  if (req.cfgSnap.maxContextTokens > 0) {
    const int promptTokens = nexus::estimateWirePromptTokens(body);
    const int room = nexus::clampOutputBudget(provider.maxTokens,
                                               req.cfgSnap.maxContextTokens,
                                               promptTokens);
    const std::string maxName = provider.maxTokensParam.empty()
                                    ? std::string("max_tokens")
                                    : provider.maxTokensParam;
    if (room < provider.maxTokens && request.HasMember(maxName.c_str()) &&
        request[maxName.c_str()].IsInt() &&
        request[maxName.c_str()].GetInt() > room) {
      const int before = request[maxName.c_str()].GetInt();
      Logger::log("[request-build] clamped " + maxName + " " +
                      std::to_string(before) + " -> " + std::to_string(room) +
                      " (context " +
                      std::to_string(req.cfgSnap.maxContextTokens) +
                      ", prompt ~" + std::to_string(promptTokens) + " tokens)",
                  Logger::WARN, "llama_client");
      request[maxName.c_str()].SetInt(room);
      // The body changed — re-serialize (only when the clamp actually fired).
      {
        cpu_probe::ScopeProbe probeSer2("req_serialize");
        body = nexus::serializeRequestBody(request);
      }
    }
  }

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
    const bool has_rf = request.HasMember("response_format");
    std::string rf_summary;
    if (has_rf) {
      const rapidjson::Value& rf = request["response_format"];
      rf_summary =
          "type=" + getString(rf, "type") + " strict=" +
          (rf.IsObject() && rf.HasMember("json_schema")
               ? (getBool(rf["json_schema"], "strict") ? "true" : "false")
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

  // The USER-AGENT: identify the agent — libcurl's default ("curl/<version>")
  // is an ANONYMOUS client, and an operator asked for an identifiable agent
  // name (2026-12-08). Per-provider override, else the built-in default. The
  // string lives on the request so the pointer outlives this function (the
  // transfer is dispatched later by the curl-multi loop).
  req.attemptUserAgent = provider.userAgent.empty()
                             ? std::string(nexus::kDefaultUserAgent)
                             : provider.userAgent;
  curl_easy_setopt(req.easy, CURLOPT_USERAGENT,
                   req.attemptUserAgent.c_str());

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

  // Capture the 429/5xx headers for THIS attempt only (Retry-After AND
  // X-RateLimit-Reset — the OpenRouter finding, 2026-12-22).
  req.retryHeaders.retryAfter.clear();
  req.retryHeaders.rateLimitResetMs.clear();
  // The response accumulator is per-ATTEMPT: the streaming branch never
  // writes it, so a stale success body from an earlier attempt surfaced in
  // the 429 diagnostics. Clearing here covers BOTH branches.
  req.responseBody.clear();
  curl_easy_setopt(req.easy, CURLOPT_HEADERDATA, &req.retryHeaders);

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
                                                            const rapidjson::Value& messages,
                                                            const rapidjson::Value& tools,
                                                            const rapidjson::Value& responseFormat,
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
  // CONNECTION HARDENING (item 5): DNS cache TTL bounds connect-phase DNS/IP
  // churn after an IP change to one minute (curl default: 120 s). TCP
  // keepalive detects dead connections at the TCP layer (~15 s) instead of
  // waiting for application-level timeouts (60 s LOW_SPEED / 300 s overall).
  curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, kConnectionDnsCacheTimeoutMs);
  curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, kConnectionTcpKeepalive);
  curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, kConnectionTcpKeepIdleSec);
  curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, kConnectionTcpKeepIntervalSec);

  // Carrier for the per-attempt state that buildAndStartAttempt needs to
  // touch. We do NOT populate the original PromptRequest fields — the sync
  // path doesn't collect them. The carrier is destroyed at function exit; its
  // destructor runs no curl cleanup (easy is the caller's handle).
  InflightRequest reqCarrier;
  reqCarrier.easy = curl;
  // Document is move-only: the carrier owns deep copies (the caller's trees
  // may be gone by the time the retry loop builds an attempt).
  reqCarrier.messages.CopyFrom(messages, reqCarrier.messages.GetAllocator());
  reqCarrier.responseFormatSnap.CopyFrom(
      responseFormat, reqCarrier.responseFormatSnap.GetAllocator());
  reqCarrier.tools.CopyFrom(tools, reqCarrier.tools.GetAllocator());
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
        provider.toolCallMode == ToolCallMode::native && tools.IsArray() && !tools.Empty();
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
    result.retryAfterHeader = reqCarrier.retryHeaders.retryAfter;
    result.rateLimitResetMs = reqCarrier.retryHeaders.rateLimitResetMs;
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
        result.retryAfterHeader = reqCarrier.retryHeaders.retryAfter;
    result.rateLimitResetMs = reqCarrier.retryHeaders.rateLimitResetMs;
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
      // The first GENERAL provider — the rotation target a chat call starts
      // from (rebuildKeyPool seats generalProviderPool). A role-reserved
      // provider at the config head must not dial the picker at the DISTILL
      // endpoint (the 2026-12-22 D4). The degenerate all-reserved fallback
      // lives in chatPoolHead (no worse than the old providers[0] pick) —
      // the same pinned seam the flat-model backfills read.
      if (const nexus::Provider* target =
              nexus::chatPoolHead(config_.providers);
          target != nullptr) {
        modelsUrl = target->apiUrl;
        apiKey = target->apiKey;
      }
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
  curl_easy_setopt(curl, CURLOPT_USERAGENT, nexus::kDefaultUserAgent);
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

  rapidjson::Document root;
  if (!parseJsonObject(body, root)) return out;
  if (root.HasMember("data") && root["data"].IsArray()) {
    for (const auto& m : root["data"].GetArray()) {
      if (m.IsObject() && m.HasMember("id") && m["id"].IsString())
        out.push_back(
            std::string(m["id"].GetString(), m["id"].GetStringLength()));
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

void LlamaClient::noteUsage_(const rapidjson::Value& root,
                              long long anchorRowId,
                              const std::string& sessionId,
                              const std::string& model) {
  if (!root.IsObject() || !root.HasMember("usage")) return;
  const rapidjson::Value& usage = root["usage"];
  // The usage payload is BY DEFINITION an object (the typed-parse
  // contract): a scalar/array usage field from a broken provider
  // response must not reach the member access below.
  if (!usage.IsObject()) return;
  const long long in = getInt64(usage, "prompt_tokens");
  const long long out = getInt64(usage, "completion_tokens");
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
    usageTotals_.lastPromptTokens = in;
    // THE GAUGE IS THE LAST RESPONSE'S OCCUPANCY (opencode parity, the
    // 2026-12-03 freeze): prompt + completion of the response that just
    // landed. A max() over responses froze the live run at 68% while later
    // prompts grew to 238K and, after a compaction, could never fall. An
    // empty usage object reports nothing and must not zero a good reading.
    if (acct.contextTotal > 0)
      usageTotals_.lastContextTokens = acct.contextTotal;
    usageTotals_.inputTokens += acct.uncachedInput;
    usageTotals_.outputTokens += out;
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
  // THE GAUGE'S DURABLE TWIN (opencode parity): the last response's full
  // occupancy. The legacy `usage.prompt_tokens` key keeps the last response's
  // prompt so an older build reseeds a comparable (prompt-only) gauge; the
  // seed path reads `usage.context_tokens` first and falls back to it.
  ctxManager_->setMemory(sessionId, "usage.context_tokens",
                         std::to_string(usageTotals_.lastContextTokens));
  ctxManager_->setMemory(sessionId, "usage.prompt_tokens",
                         std::to_string(usageTotals_.lastPromptTokens));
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
  const std::string prompt = nexus::buildCompactionPrompt(cmsgs, prevSummary);
  try {
    // Plain-prose-era comment retired — the 2026-12-13 audit made the
    // contract STRUCTURED MARKDOWN; the 2026-12-27 echo fix enforces it.
    //
    // THE SYNC PATH DOES NOT TAKE THE POOL'S LEASE (2026-12-17): this call
    // runs on the DISPATCH-LOOP thread — the same thread that must service
    // the other workers' sockets — so waiting for a free provider here
    // would DEADLOCK (the holders could never land while this thread is
    // parked in the summary). The summary therefore rides the pool the
    // plain way ✓ (one extra request on an endpoint that may also carry a
    // worker's flight ✓) — the reservation governs the ASYNC workers ✓.
    //
    // THE TWO-ATTEMPT LOOP (the 2026-12-27 echo fix): attempt 0 is the
    // plain summarize call; a reply that passes the sanity gate but does
    // NOT fill the template (no "## " heading — the ECHO class: the live
    // incident copied a conversation message, 166 tokens replacing 779K)
    // earns ONE retry carrying opencode's NUDGE. An empty/invalid reply is
    // NOT retried (transport/generation failure — the old contract ✓); a
    // second unstructured reply is refused (the caller keeps its previous
    // shape ✓).
    for (int attempt = 0; attempt < 2; ++attempt) {
      summary = generateRaw(attempt == 0
                                ? prompt
                                : prompt + "\n\n" + nexus::kCompactionNudge);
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
      if (summary.empty() || nexus::summaryLooksStructured(summary)) break;
      // The echo class: never recorded ✓ — log the retry (attempt 0 only;
      // a second failure falls through to the empty/invalid refusal below ✓).
      if (attempt == 0)
        Logger::log("[compaction] the summary did not fill the template "
                    "(the echo class) — nudging once",
                    Logger::WARN, "llama_client");
      summary.clear();
    }
  } catch (...) {
    Logger::log("Context compaction: summarizer call threw; the caller "
                "keeps its previous shape",
                Logger::WARN, "llama_client");
    return "";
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
// THE REPLY CONTRACT (raw_generate.h ✓): the unwrap runs through the pure
// seam ✓ — a finish_reason=="length" reply is TRUNCATED and degrades to
// the empty string ✓ (the one-shot has no continuation loop ✓); the content
// member accepts BOTH wire shapes ✓; reasoning_content / refusal are never
// borrowed ✓. Failures (non-200, parse, missing choices/message/content,
// truncation) propagate as an empty string so a transient hiccup degrades
// to the plain sliding window (no failed turn) ✓.
std::string LlamaClient::doRawGenerate(const std::string& prompt,
                                       const std::string& systemPrompt,
                                       const ApiKeyRotator* altRotator) {
  CURL* curl = curl_easy_init();
  if (!curl) return "Error: curl init failed";

  // THE CALLER'S SYSTEM PROMPT. The default is the compaction's system
  // prompt (kCompactionSystemPrompt ✓ — the 2026-12-27 contradiction fix:
  // it MATCHES the structured-markdown contract the user message carries;
  // the old "concise plain prose" default outranked that contract and
  // produced flat/echoed output), but a caller with a DIFFERENT contract
  // (the memory distiller — its JSON array) must pass its own: the system
  // prompt outranks the user message.
  const std::string kRawSystem =
      systemPrompt.empty() ? std::string(nexus::kCompactionSystemPrompt)
                           : systemPrompt;

  rapidjson::Document messages;
  messages.SetArray();
  auto& msgAlloc = messages.GetAllocator();
  {
    rapidjson::Value systemMsg(rapidjson::kObjectType);
    systemMsg.AddMember("role", makeString("system", msgAlloc), msgAlloc);
    systemMsg.AddMember("content", makeString(kRawSystem, msgAlloc), msgAlloc);
    messages.PushBack(systemMsg, msgAlloc);
  }
  {
    rapidjson::Value userMsg(rapidjson::kObjectType);
    userMsg.AddMember("role", makeString("user", msgAlloc), msgAlloc);
    userMsg.AddMember("content", makeString(prompt, msgAlloc), msgAlloc);
    messages.PushBack(userMsg, msgAlloc);
  }

  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);  // explicit: curl default
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);  // explicit: curl default

  // No response_format: a summary is prose. Ship an empty format block so
  // buildRequestBody omits response_format entirely. `altRotator` = the
  // role-dispatched pool; null = the general chat pool.
  // Null roots: buildRequestBody's gates read IsArray()/IsNull(), so a null
  // tools/responseFormat value means "omit the field" exactly as before.
  const rapidjson::Document kNoTools;
  const rapidjson::Document kNoResponseFormat;
  auto result = performWithRotation(curl, messages,
                                    kNoTools,            // tools
                                    kNoResponseFormat,   // no response_format
                                    /*sendToolChoice=*/false,
                                    /*stream=*/false,
                                    altRotator);
  curl_easy_cleanup(curl);

// Unwrap the OpenAI/NIM chat-completion envelope and return the content.
// The unwrap runs through the pure seam (raw_generate.h ✓): every failure
// class logs its reason WITH the finish_reason (the silence class is dead
// ✓) and degrades to the empty string ✓.
  auto bodyPreview = [](const std::string& body) {
    return body.size() > 200 ? body.substr(0, 200) + "..." : body;
  };
  if (result.httpCode != 200) {
    Logger::log("generateRaw: non-200 (http=" +
                std::to_string(result.httpCode) + ") body=" +
                bodyPreview(result.body),
                Logger::INFO, "llama_client");
    return std::string();
  }
  const RawGenerateResult parsed = parseRawGenerateResult(result.body);
  if (parsed.fail != RawGenerateResult::Fail::None) {
    const char* cls = "";
    switch (parsed.fail) {
      case RawGenerateResult::Fail::ParseError:
        cls = "body JSON parse failed";
        break;
      case RawGenerateResult::Fail::NoChoices:
        cls = "choices missing/empty";
        break;
      case RawGenerateResult::Fail::NoMessage:
        cls = "message missing";
        break;
      case RawGenerateResult::Fail::NoContent:
        cls = "message.content missing (neither the string nor the "
              "text-blocks shape)";
        break;
      case RawGenerateResult::Fail::Truncated:
        cls = "finish_reason=length — the reply is TRUNCATED; the partial "
              "is discarded";
        break;
      case RawGenerateResult::Fail::None:
        break;  // guarded above — unreachable ✓
    }
    Logger::log(std::string("generateRaw: ") + cls + " | finish_reason=" +
                    (parsed.finishReason.empty() ? std::string("<none>")
                                                 : parsed.finishReason) +
                    " | body preview: " + bodyPreview(result.body),
                parsed.fail == RawGenerateResult::Fail::Truncated
                    ? Logger::WARN
                    : Logger::INFO,
                "llama_client");
    return std::string();
  }
  Logger::log("generateRaw: ok, finish_reason=" +
                  (parsed.finishReason.empty() ? std::string("<none>")
                                              : parsed.finishReason) +
                  ", content=" + bodyPreview(parsed.content),
              Logger::INFO, "llama_client");
  return parsed.content;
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
      // THE RESERVATION ends with the request ✓ — the provider is free for
      // another worker ✓ (a client that dies must never strand a provider
      // in the pool's lease ✓).
      releaseHeldProvider(r);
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
//
// 3.1 THE PROVIDER WAIT (the reservation, 2026-12-17): a request parked at
// AwaitingProvider (every provider in the pool was held by a live worker)
// tries again here — a worker released one when its flight landed ✓. The
// wait has a real wake source (the holders' sockets ✓) so this is not a
// busy-spin ✓.
for (auto it = inflight_.begin(); it != inflight_.end(); /* bumped in body */) {
  bool reAdd = false;
  if (it->phase == InflightPhase::AwaitingProvider) {
    try {
      reAdd = armAttempt(*it);
    } catch (const std::bad_alloc& e) {
      Logger::log(std::string("[dispatch] AwaitingProvider kick armAttempt "
                  "threw bad_alloc: ") + e.what() +
                  " session=" + it->sessionIdSnap + " iter=" + std::to_string(it->iteration),
                  Logger::ERROR, "llama_client");
      it->phase = InflightPhase::Done;
      it->finalReply.setText(std::string("Error: bad_alloc while waiting for a provider (") + e.what() + ")");
      it->finalOk = false;
    } catch (const std::exception& e) {
      Logger::log(std::string("[dispatch] AwaitingProvider kick armAttempt threw: ")
                  + e.what() + " session=" + it->sessionIdSnap,
                  Logger::ERROR, "llama_client");
      it->phase = InflightPhase::Done;
      it->finalReply.setText(std::string("Error: ") + e.what() + " (provider wait)");
      it->finalOk = false;
    }
  } else {
    if (it->phase != InflightPhase::BuildingBody) { ++it; continue; }
    try {
      reAdd = stepInflight(*it);
    } catch (const std::bad_alloc& e) {
      Logger::log(std::string("[dispatch] BuildingBody kick stepInflight "
                  "threw bad_alloc: ") + e.what() +
                  " session=" + it->sessionIdSnap + " iter=" + std::to_string(it->iteration),
                  Logger::ERROR, "llama_client");
      it->phase = InflightPhase::Done;
      it->finalReply.setText(std::string("Error: bad_alloc in BuildingBody phase (") + e.what() + ")");
      it->finalOk = false;
    } catch (const std::exception& e) {
      Logger::log(std::string("[dispatch] BuildingBody kick stepInflight threw: ")
                  + e.what() + " session=" + it->sessionIdSnap,
                  Logger::ERROR, "llama_client");
      it->phase = InflightPhase::Done;
      it->finalReply.setText(std::string("Error: ") + e.what() + " (BuildingBody phase)");
      it->finalOk = false;
    }
  }
  if (it->phase == InflightPhase::Done) {
    try {
      if (it->external) captureExternalResult(*it);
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
    // THE RESERVATION ends with the request ✓ — the provider is free for
    // another worker ✓.
    releaseHeldProvider(*it);
    it = inflight_.erase(it);
    inFlightCount_.store(inflight_.size());
    // Turn-end edge: busy=0 only when the lane actually drained.
    if (inflight_.empty() && turnSink) turnSink(false);
  } else {
    // THE RESERVATION ends when the request leaves the wire ✓ — a request
    // that is ON the wire (the inline re-arm ✓) keeps its hold ✓.
    if (it->phase != InflightPhase::InflightHTTP) releaseHeldProvider(*it);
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
  // THE RESERVATION ends with the FLIGHT ✓ — the request is off the wire
  // ✓ (the tool round, the nudge, the backoff and the provider wait all
  // run without occupying the endpoint ✓). A re-arm inside stepInflight
  // takes a fresh provider ✓ (the release-before-acquire order ✓).
  releaseHeldProvider(*it);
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
    it->finalReply.setText(std::string("Error: bad_alloc in post-HTTP phase (") + e.what() + ")");
  it->finalOk = false;
  } catch (const std::exception& e) {
    Logger::log(std::string("[dispatch] completion-pull stepInflight threw: ")
                + e.what() + " session=" + it->sessionIdSnap +
                " httpCode=" + std::to_string(it->lastHttpCode),
                Logger::ERROR, "llama_client");
    it->phase = InflightPhase::Done;
    it->finalReply.setText(std::string("Error: ") + e.what() + " (post-HTTP phase)");
  it->finalOk = false;
  }
  if (it->phase == InflightPhase::Done) {
    try {
      if (it->external) captureExternalResult(*it);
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
    // THE RESERVATION ends with the request ✓ (the terminal reply or the
    // fatal error ✓) — the provider is free for another worker ✓.
    releaseHeldProvider(*it);
    inflight_.erase(it);
    inFlightCount_.store(inflight_.size());
    if (inflight_.empty() && turnSink) turnSink(false);  // lane drained
  } else {
    // THE RESERVATION ends when the request leaves the wire ✓ (the tool
    // round, the nudge, the backoff, the provider wait ✓) — the provider is
    // free for another worker ✓. A request that stays ON the wire (the
    // inline 429 re-arm ✓) keeps its hold ✓.
    if (it->phase != InflightPhase::InflightHTTP) releaseHeldProvider(*it);
    if (reAdd) curl_multi_add_handle(multi, easy);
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
      r.finalReply.setText(std::string("Error: bad_alloc in backoff re-arm phase (") + e.what() + ")");
  r.finalOk = false;
      try {
        if (r.external) captureExternalResult(r);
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
      r.finalReply.setText(std::string("Error: ") + e.what() + " (backoff re-arm phase)");
  r.finalOk = false;
      try {
        if (r.external) captureExternalResult(r);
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
    // THE RESERVATION ends with the FLIGHT ✓ — the request is off the wire
    // ✓ (a re-arm inside stepInflight takes a fresh provider ✓).
    releaseHeldProvider(*dit);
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
      dit->finalReply.setText(std::string("Error: ") + e.what() + " (pre-wait drain)");
  dit->finalOk = false;
    }
    if (dit->phase == InflightPhase::Done) {
      try {
        if (dit->external) captureExternalResult(*dit);
        emitReplyAndLog(*dit, replySink);
      } catch (const std::exception& e) {
        Logger::log(std::string("[dispatch] pre-wait drain emit threw: ")
                    + e.what(), Logger::ERROR, "llama_client");
      }
      if (dit->easy) { curl_easy_cleanup(dit->easy); dit->easy = nullptr; }
      // THE RESERVATION ends with the request ✓ — the provider is free for
      // another worker ✓.
      releaseHeldProvider(*dit);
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
      // THE RESERVATION ✓ — the flight is over (the handle left the multi)
      // → the hold is released ✓ and the rotate takes the next FREE
      // provider ✓ (the rotated one when it is free ✓).
      releaseHeldProvider(r);
      if (!armAttempt(r, r.perRequestRotator->currentKeyIndex())) {
        // The pool is saturated — the request parks at AwaitingProvider ✓
        // and the pump re-kicks it ✓ (the handle is NOT re-added here ✓).
        break;
      }
      curl_multi_add_handle(multi, r.easy);
      break;
    }
    // Pool exhausted: honest envelope, never a truncated reply-as-success.
    // DRAIN INLINE: a request killed OUTSIDE the completion-pull never
    // generates a CURLMSG_DONE, so a bare phase=Done parks it in `inflight_`
    // forever. Emit + cleanup + erase here, mirroring the pre-wait drain.
    curl_multi_remove_handle(multi, r.easy);
    releaseHeldProvider(r);
    r.phase = InflightPhase::Done;
    r.finalReply.setText("stream stalled (no data for " +
        std::to_string(budget / 1000) + "s); all providers exhausted");
  r.finalOk = true;
    try {
      if (r.external) captureExternalResult(r);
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
      // Document is move-only: the snapshot owns a deep copy.
      ireq.responseFormatSnap.CopyFrom(
          responseFormat_, ireq.responseFormatSnap.GetAllocator());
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
  // THE RESERVATION: a request that dies with the list must not strand its
  // provider in the pool's lease ✓.
  for (auto& r : inflight_) releaseHeldProvider(r);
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
      // A request parked at BuildingBody is WAITING FOR A RE-KICK: the
      // steer-at-turn-close drain (a Ctrl+S or a settle notice that
      // arrived while the FINAL request was in flight), the operator
      // cancel drain, the context-overflow salvage and the abort path all
      // re-arm by setting the phase and returning. Such a request has NO
      // curl handle in the multi -- so NOTHING wakes the wait below and
      // the agent parks until the 1-hour safety net expires (the UI stuck
      // busy, the operator's next prompt stuck in the queue). Cap the wait
      // to 0 when one is pending: the next pumpCore kicks it (block 3) and
      // the request goes straight back on the wire.
      for (const auto& r : inflight) {
        if (r.phase == InflightPhase::BuildingBody) {
          waitMs = 0;
          break;
        }
      }
      // THE PROVIDER WAIT (the reservation, 2026-12-17): a request parked
      // at AwaitingProvider waits for a provider to be RELEASED — the
      // release happens when a holder's flight lands ✓. The holder may
      // live in ANOTHER client (a subagent child's own dispatch loop), so
      // its socket is not in THIS multi — the wait must therefore re-check
      // the pool on a short cadence ✓ (250ms ✓ — the same safety cadence
      // the subagent wave uses ✓). NOT a busy-spin ✓ (the loop sleeps in
      // the wait ✓).
      for (const auto& r : inflight) {
        if (r.phase == InflightPhase::AwaitingProvider) {
          if (waitMs < 0 || waitMs > 250) waitMs = 250;
          break;
        }
      }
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
    // THE RESERVATION ends with the request ✓ — the provider is free for
    // another worker ✓ (a shutdown must not strand the pool ✓).
    releaseHeldProvider(r);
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
static std::string writeEventJson(const rapidjson::Value& v) {
  return serializeJson(v);
}

std::string LlamaClient::surfacePayload(const rapidjson::Value& body) {
  return nexus::surfacePayload(serializeJson(body));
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

// messageText moved to history_message.h (2026-12-26 reasoning mirror,
// Task 5) so the estimator/summarizer seam is testable; it now includes the
// projected message's reasoning.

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
    const std::string text = nexus::messageText(m);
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
        cm.content = nexus::messageText(pm);  // text + reasoning + calls ✓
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
    rapidjson::Document start;
    start.SetObject();
    start.AddMember("compactionId", makeInt64(compactionId),
                    start.GetAllocator());
    appendEvent(sessionId, "compaction/start", writeEventJson(start));

    rapidjson::Document sum;
    sum.SetObject();
    auto& salloc = sum.GetAllocator();
    sum.AddMember("compactionId", makeInt64(compactionId), salloc);
    sum.AddMember("summary", makeString(summary, salloc), salloc);
    {
      rapidjson::Value range(rapidjson::kObjectType);
      range.AddMember("start", makeInt64(startSeq), salloc);
      range.AddMember("end", makeInt64(endSeq), salloc);
      sum.AddMember("shadowedRange", range, salloc);
    }
    rapidjson::Value shadowed(rapidjson::kArrayType);
    for (const auto& node : span)
      shadowed.PushBack(makeInt64(node.seq), salloc);
    sum.AddMember("shadowedSeqs", shadowed, salloc);
    sum.AddMember("shadowedTokenCount", makeInt64(before), salloc);
    appendEvent(sessionId, "compaction/summary", writeEventJson(sum));

    // The replacement's payload: the surfaceOp FIRST (the fold's scanner
    // takes the first match) and in the REPLACE form.
    rapidjson::Document replBody;
    replBody.SetObject();
    auto& ralloc = replBody.GetAllocator();
    rapidjson::Value cited(rapidjson::kArrayType);
    for (const auto& node : span) cited.PushBack(makeInt64(node.seq), ralloc);
    replBody.AddMember("sourceEventSeqs", cited, ralloc);
    replBody.AddMember("role", makeString("user", ralloc), ralloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("content",
                    makeString(nexus::checkpointMessage(summary), ralloc),
                    ralloc);
      replBody.AddMember("message", msg, ralloc);
    }
    const std::string replPayload =
        "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":" +
        std::to_string(startSeq) + ",\"endSeq\":" + std::to_string(endSeq) +
        "}," + writeEventJson(replBody).substr(1);
    appendEvent(sessionId, "user/message", replPayload);

    rapidjson::Document end;
    end.SetObject();
    end.AddMember("compactionId", makeInt64(compactionId),
                  end.GetAllocator());
    end.AddMember("ok", makeBool(true), end.GetAllocator());
    appendEvent(sessionId, "compaction/end", writeEventJson(end));
  }

  // THE MEASURED BASELINE DIES WITH THE SHAPE: the compacted surface is a
  // new context, so the next request re-establishes the provider's count.
  //
  // THE GAUGE IS NOT REWRITTEN HERE (opencode parity): it shows the LAST
  // response's occupancy, and that response measured the pre-compaction
  // shape. The next response reports the compacted shape's prompt and the
  // gauge drops to it — exactly when the provider's own number arrives.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    promptMeasurement_ = PromptMeasurement();
  }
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
  }
  // THE SUMMARY'S CHANNEL (2026-12-12, the B1 ruling): the body is CONTENT
  // — the UI renders it as markdown and persists it as a transcript row ✓.
  // The Info fallback keeps the summary visible when no sink is wired ✓ (the
  // summary is NEVER dropped ✓).
  //
  // THE BANNER'S COUNTS (the 2026-12-13 live audit — opencode parity): the
  // shadowed span's tokens ("in") and the summary's tokens ("out") ride
  // with the body so the UI can label the banner ✓.
  if (auto cs = compactionSinkSnapshot())
    cs(summary, before, after);
  else if (auto info = infoSinkSnapshot())
    info(summary);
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
  // prompt (the logged one is the session's record). The rebuild lands in a
  // FRESH document (Document is move-only; the allocator swap is the move).
  rapidjson::Document rebuilt;
  rebuilt.SetArray();
  auto& alloc = rebuilt.GetAllocator();
  if (req.messages.IsArray() && !req.messages.Empty()) {
    rapidjson::Value systemMsg;
    systemMsg.CopyFrom(req.messages[0], alloc);
    rebuilt.PushBack(systemMsg, alloc);
  }
  req.msgRowIds.clear();
  req.checkpointMsgIndex = -1;
  req.msgRowIds.push_back(0);
  for (const auto& m : newProjected) {
    if (m.role == "system") continue;
    // THE SAME writer the live round uses (history_message.h) — the replay
    // and the live history are byte-identical by construction.
    nexus::appendProjectedHistoryMessage(rebuilt, alloc, m);
    req.msgRowIds.push_back(m.seq);
    req.promptAnchorRowId = m.seq;
  }
  req.messages = std::move(rebuilt);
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
  if (!req.messages.IsArray() || req.messages.Empty()) return false;
  rapidjson::Document rebuiltMessages;
  rebuiltMessages.SetArray();
  auto& alloc = rebuiltMessages.GetAllocator();
  {
    rapidjson::Value systemMsg;
    systemMsg.CopyFrom(req.messages[0], alloc);  // the system entry, verbatim
    rebuiltMessages.PushBack(systemMsg, alloc);
  }
  // Prune the middle band: anything between the system row and the most
  // recent assistant echo. The row ids ride along — a dropped message must
  // drop its id too, or the checkpoint covers the wrong rows.
  const rapidjson::SizeType count = req.messages.Size();
  std::vector<rapidjson::Document> middle;
  std::vector<long long> middleIds;
  for (rapidjson::SizeType i = 1; i + 1 < count; ++i) {
    rapidjson::Document copy;
    copy.CopyFrom(req.messages[i], copy.GetAllocator());
    middle.push_back(std::move(copy));
    middleIds.push_back(i < req.msgRowIds.size() ? req.msgRowIds[i] : 0);
  }
  std::vector<long long> rebuiltIds;
  rebuiltIds.push_back(req.msgRowIds.empty() ? 0 : req.msgRowIds[0]);
  for (std::size_t k = 0; k < middle.size(); ++k) {
    rapidjson::Document& m = middle[k];
    const long long id = middleIds[k];
    const std::string content = getString(m, "content");
    if (content.empty()) continue;  // dropped -> its id is dropped too
    // the pruner works on CompactionMsg rows: shrink the ones that look
    // like tool payloads (envelope with tool_calls, or "Tool result ..."),
    // char=token budget (kCompactionHeadroom covers the rest).
    if (content.size() > 8192 &&
        (content.find("\"tool_calls\"") != std::string::npos ||
         content.rfind("Tool result", 0) == 0)) {
      std::vector<nexus::CompactionMsg> one{
          nexus::CompactionMsg{0, getString(m, "role"), content}};
      nexus::pruneToolResults(one);
      rapidjson::Value& contentV = m["content"];
      contentV.SetString(
          one[0].content.c_str(),
          static_cast<rapidjson::SizeType>(one[0].content.size()),
          m.GetAllocator());
    }
    rapidjson::Value copy;
    copy.CopyFrom(m, alloc);
    rebuiltMessages.PushBack(copy, alloc);
    rebuiltIds.push_back(id);
  }
  {
    rapidjson::Value tail;
    tail.CopyFrom(req.messages[count - 1], alloc);  // the user prompt, verbatim
    rebuiltMessages.PushBack(tail, alloc);
  }
  if (!req.msgRowIds.empty())
    rebuiltIds.push_back(req.msgRowIds.back());
  req.messages = std::move(rebuiltMessages);
  req.msgRowIds = std::move(rebuiltIds);
  // Next attempt rebuilds the body off this trimmed array (the BuildingBody
  // branch is the one that serializes). The request stays alive.
  return true;
}

// Validate the model's response against the response_format schema
// using valijson when available, falling back to the structural check.
static bool isValidEnvelope(const std::string& content,
                            const rapidjson::Value& responseFormat) {
  return nexus::validateResponseAgainstSchema(content, responseFormat);
}

bool LlamaClient::stepInflight(InflightRequest& req) {
  switch (req.phase) {
    case InflightPhase::BuildingBody:         return stepBuildingBody(req);
    case InflightPhase::AwaitingProvider:     return false;  // the pump re-kicks it
    case InflightPhase::InflightHTTP:         return stepInflightHttp(req);
    case InflightPhase::ParsingReply:         return stepParsingReply(req);
    case InflightPhase::ToolCallPending:      return stepToolCallPending(req);
    case InflightPhase::NudgePending:         return stepNudgePending(req);
    case InflightPhase::AwaitingRetryBackoff: return stepAwaitingRetryBackoff(req);
    case InflightPhase::Done:                 return false;
  }
  return false;  // unreachable; silences -Wreturn-type
}

// THE ERROR-CLOSE STEER DRAIN (the operator's 2026-12-21 ruling: "steer
// was sent, error, turn end … its supposed to drain before turn end which
// would keep the turn open"). A turn must never end with an unconsumed
// steer — the interrupt (async-cancel), the clean final, the
// finalStepNoTools and the abort closes all drain; the ERROR closes were
// the last gaps (the live incident: the retry-budget error ended the turn
// with the operator's Ctrl+S stranded in the queue until the NEXT prompt's
// boundary finally consumed it).
//
// Shape (the sibling sites'): the error becomes the ASSISTANT ECHO in the
// context (the model must know the previous attempt failed), the pending
// steers become the next user messages (drainSteers persists them to the
// typed log and echoes them to the UI), and the request re-arms ONCE
// (BuildingBody). Bounded by construction: the drain EMPTIES the queue, so
// if the re-armed attempt fails the same way the close proceeds with the
// queue empty — one extra attempt, never a loop.
bool LlamaClient::keepOpenForSteers(InflightRequest& req,
                                    const std::string& errorText) {
  if (steerPending() == 0) return false;
  auto& alloc = req.messages.GetAllocator();
  rapidjson::Value echo(rapidjson::kObjectType);
  echo.AddMember("role", makeString("assistant", alloc), alloc);
  echo.AddMember("content", makeString(errorText, alloc), alloc);
  req.messages.PushBack(echo, alloc);
  req.msgRowIds.push_back(0);  // the echo is not a durable row
  if (drainSteers(req, req.messages, &req.msgRowIds,
                  &req.promptAnchorRowId) <= 0)
    return false;
  Logger::log("[async-http] req=" + std::to_string(req.reqId) +
                  " kept open: drained pending steer(s) at an error close; "
                  "re-arming",
              Logger::INFO, "llama_client");
  req.nudgeCount = 0;  // a fresh nudge budget for the re-arm (the abort
                       // site's contract)
  req.phase = InflightPhase::BuildingBody;
  return true;
}

// Steer drain: each steered line becomes a user-role message on
// req.messages AND is persisted to the conversation db; the InfoSink echo
// tells the UI it landed. `ids` (when given) rides along so the request's
// row-id mapping stays aligned with the messages array. THE COALESCING:
// CONSECUTIVE OPERATOR steers become ONE user message (the texts joined by
// "\n\n"); a NOTICE (a settle notice) stays its own developer message and
// BREAKS the operator run.
int LlamaClient::drainSteers(InflightRequest& req, rapidjson::Document& msgs,
                             std::vector<long long>* ids, long long* anchor) {
  std::deque<SteerEntry> batch;
  {
    std::lock_guard<std::mutex> lk(steerMutex_);
    if (!steerQueue_.empty()) batch.swap(steerQueue_);
  }
  std::vector<nexus::SteerInput> inputs;
  inputs.reserve(batch.size());
  for (const auto& s : batch)
    inputs.push_back(nexus::SteerInput{s.text, s.notice, s.label});
  const std::vector<nexus::SteerGroup> groups = nexus::coalesceSteers(inputs);
  bool operatorSteer = false;
  auto& alloc = msgs.GetAllocator();
  for (const auto& g : groups) {
    // The NOTICE rides as a developer message in the typed log — the
    // environment speaking, not the operator.
    const char* role = g.notice ? "developer" : "user";
    rapidjson::Value um(rapidjson::kObjectType);
    um.AddMember("role", makeString(role, alloc), alloc);
    um.AddMember("content", makeString(g.text, alloc), alloc);
    msgs.PushBack(um, alloc);
    // The event — the log's record of the injection. The legacy
    // conversation_history row is no longer written.
    rapidjson::Document ev;
    ev.SetObject();
    auto& ealloc = ev.GetAllocator();
    ev.AddMember("role", makeString(role, ealloc), ealloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("content", makeString(g.text, ealloc), ealloc);
      ev.AddMember("message", msg, ealloc);
    }
    const long long seq =
        appendEvent(req.sessionIdSnap,
                    g.notice ? "developer/message" : "user/message",
                    surfacePayload(ev));
    if (ids) ids->push_back(seq);
    if (seq > 0 && anchor) *anchor = seq;
    Logger::log("steer injected: " + g.text, Logger::INFO, "llama_client");
    emitSteerEcho(g.notice, g.label, g.text);
    if (!g.notice) operatorSteer = true;
  }
  // THE GUARD RESET ✓ — an operator steer (the user-role group ✓) changes
  // the turn's context ✓; repetition across it is not a stuck loop ✓. A
  // settle notice (the developer-role group ✓) does NOT reset ✓.
  if (operatorSteer) req.repeatGuard.reset();
  return (int)groups.size();
}

// ============================================================
// BuildingBody — first entry OR re-entry after tool/nudge.
// ============================================================
bool LlamaClient::stepBuildingBody(InflightRequest& req) {
  if (!req.easy) {
    req.easy = curl_easy_init();
    if (!req.easy) {
      req.phase = InflightPhase::Done;
      req.finalReply.setText("Error: curl_easy_init failed");
  req.finalOk = false;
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
      req.finalReply.setText("Error: no LLM providers configured");
  req.finalOk = false;
      return false;
    }

    // ----- Build the system prompt with embedded tool vocab -------------
    // The sync path's config snapshot, rebuilt here: the LlamaClient globals
    // are off-limits on this path.
    rapidjson::Document toolsJson =
        toolManager_->getToolsJson(/*includeAdmin=*/true);
    // NATIVE tools: the tools array rides the REQUEST; the server teaches
    // the model. The schema-mode contract below (teaching + vocab text) is
    // schema-mode only — teaching the JSON contract to a native request
    // confuses the model into hand-writing the structure the transport
    // handles.
    const bool nativeMode = req.cfgSnap.toolCallMode == ToolCallMode::native;
    // shipped per-attempt when the provider opts in (Document is move-only)
    req.tools.CopyFrom(toolsJson, req.tools.GetAllocator());

    // System prompt comes ONLY from config (no fallback, no persona).
    std::string systemContent = req.systemPromptSnap;

    if (!nativeMode) {
      // THE ONE SHAPE (2026-12-04): the schema carrier's reply IS the
      // native assistant message — `content` + `tool_calls[]` with the
      // NESTED entry. This text must match prompts/system.md and
      // schemas/default.json EXACTLY: a stale contract here teaches the
      // model a dialect the parser rejects (the flat
      // `{"id","name","arguments"}` form is dead).
      systemContent +=
          "\n\nThe JSON object MUST contain both \"content\" and \"tool_calls\". "
          "To answer the user, put your reply text in content and leave "
          "tool_calls empty: {\"content\":\"<reply>\",\"tool_calls\":[]}. "
          "To call a tool, put the call in tool_calls: "
          "{\"content\":\"\",\"tool_calls\":[{\"id\":\"call_1\",\"type\":\"function\","
          "\"function\":{\"name\":\"<tool>\",\"arguments\":\"{<json-args>}\"}}]}. "
          "The function.arguments field is a JSON STRING containing the args "
          "object, not the object itself. Do not write any text outside the "
          "JSON object.";
    }

    if (!nativeMode && toolsJson.IsArray() && !toolsJson.Empty()) {
      systemContent +=
          "\n\nTools (only call one when you genuinely need its data; otherwise just answer):\n";
      for (const auto& t : toolsJson.GetArray()) {
        const rapidjson::Value& fn =
            (t.IsObject() && t.HasMember("function")) ? t["function"] : t;
        std::string name = getString(fn, "name");
        std::string desc = getString(fn, "description");
        std::string params;
        const rapidjson::Value* props = nullptr;
        if (fn.IsObject() && fn.HasMember("parameters") &&
            fn["parameters"].IsObject() &&
            fn["parameters"].HasMember("properties") &&
            fn["parameters"]["properties"].IsObject()) {
          props = &fn["parameters"]["properties"];
        }
        if (props) {
          bool first = true;
          for (auto it = props->MemberBegin(); it != props->MemberEnd(); ++it) {
            if (!first) params += ", ";
            params.append(it->name.GetString(), it->name.GetStringLength());
            first = false;
          }
        }
        std::string line = "- " + name;
        if (!desc.empty()) line += ": " + desc;
        if (!params.empty()) line += " (args: " + params + ")";
        systemContent += line + "\n";
      }
      systemContent +=
          "\nAfter a tool result comes back, you'll see it as a tool message; "
          "then reply normally in content.";
    }

    // ----- Build messages[] = system + surface + user -------------------
    // The log is the record: the messages come from the FOLDED SURFACE. The
    // legacy conversation_history fetch is the FALLBACK (a session with no
    // events yet), so a normal request does no legacy read at all.
    req.messages.SetArray();
    req.msgRowIds.clear();
    req.checkpointMsgIndex = -1;
    {
      auto& alloc = req.messages.GetAllocator();
      rapidjson::Value systemMsg(rapidjson::kObjectType);
      systemMsg.AddMember("role", makeString("system", alloc), alloc);
      systemMsg.AddMember("content", makeString(systemContent, alloc), alloc);
      req.messages.PushBack(systemMsg, alloc);
    }
    req.msgRowIds.push_back(0);  // the system message is not a db row
    // THE TURN'S FIRST EVENT: turn/start, then the system message (the
    // surface's node 0 — once per session), then the operator's prompt.
    {
      const long long turnId = nextTurnId();
      req.turnId = turnId;
      rapidjson::Document t;
      t.SetObject();
      t.AddMember("turn", makeInt64(turnId), t.GetAllocator());
      appendEvent(req.sessionIdSnap, "turn/start", writeEventJson(t));
      if (!ctxManager_ ||
          !ctxManager_->hasEventType(req.sessionIdSnap, "system/message")) {
        rapidjson::Document s;
        s.SetObject();
        auto& salloc = s.GetAllocator();
        s.AddMember("role", makeString("system", salloc), salloc);
        rapidjson::Value msg(rapidjson::kObjectType);
        msg.AddMember("content", makeString(systemContent, salloc), salloc);
        s.AddMember("message", msg, salloc);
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
      auto& alloc = req.messages.GetAllocator();
      for (const auto& m : projected) {
        // The system node is the surface's node 0 — the request ships the
        // CURRENT composed system prompt.
        if (m.role == "system") continue;
        // THE NATIVE PAIRING: the assistant's tool calls ride with the
        // message ✓ (the model sees its own calls ✓) and the result is the
        // addressed role:"tool" row ✓ — the SAME writers the live round
        // uses (history_message.h), so a resumed session ships exactly the
        // history the live session did ✓.
        nexus::appendProjectedHistoryMessage(req.messages, alloc, m);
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
    {
      auto& alloc = req.messages.GetAllocator();
      rapidjson::Value userMsg(rapidjson::kObjectType);
      userMsg.AddMember("role", makeString("user", alloc), alloc);
      userMsg.AddMember("content", makeString(req.fullPrompt, alloc), alloc);
      req.messages.PushBack(userMsg, alloc);
    }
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
      if (!memoryBlock.empty() && req.messages.IsArray() &&
          !req.messages.Empty()) {
        std::string composed = getString(req.messages[0], "content");
        composed += "\n\n";
        composed += memoryBlock;
        rapidjson::Value& contentV = req.messages[0]["content"];
        contentV.SetString(
            composed.c_str(),
            static_cast<rapidjson::SizeType>(composed.size()),
            req.messages.GetAllocator());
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
      rapidjson::Document u;
      u.SetObject();
      auto& ualloc = u.GetAllocator();
      u.AddMember("role", makeString("user", ualloc), ualloc);
      {
        rapidjson::Value msg(rapidjson::kObjectType);
        msg.AddMember("content", makeString(req.fullPrompt, ualloc), ualloc);
        u.AddMember("message", msg, ualloc);
      }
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
    drainSteers(req, req.messages, &req.msgRowIds, &req.promptAnchorRowId);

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
    rapidjson::Document s;
    s.SetObject();
    s.AddMember("turn", makeInt64(req.turnId), s.GetAllocator());
    s.AddMember("step", makeInt64(step), s.GetAllocator());
    appendEvent(req.sessionIdSnap, "step/start", writeEventJson(s));

    rapidjson::Document h;
    h.SetObject();
    auto& halloc = h.GetAllocator();
    h.AddMember("config",
                makeString(req.cfgSnap.model + "|" +
                               std::to_string(req.cfgSnap.maxContextTokens) +
                               "|" +
                               std::to_string(req.cfgSnap.temperature),
                           halloc),
                halloc);
    rapidjson::Value names(rapidjson::kArrayType);
    if (req.tools.IsArray()) {
      for (const auto& t : req.tools.GetArray()) {
        const rapidjson::Value& fn =
            (t.IsObject() && t.HasMember("function")) ? t["function"] : t;
        names.PushBack(makeString(getString(fn, "name"), halloc), halloc);
      }
    }
    h.AddMember("tools", names, halloc);
    appendEvent(req.sessionIdSnap, "request/header", writeEventJson(h));

    rapidjson::Document c;
    c.SetObject();
    auto& calloc = c.GetAllocator();
    c.AddMember("provider",
                makeString(req.perRequestRotator
                               ? req.perRequestRotator->currentProvider().name
                               : std::string(),
                           calloc),
                calloc);
    c.AddMember("model", makeString(req.cfgSnap.model, calloc), calloc);
    appendEvent(req.sessionIdSnap, "request/context", writeEventJson(c));
  }

  // Arm the next HTTP attempt on a HELD provider (the reservation ✓).
  // (on a 429 retry the rotator already advanced in AwaitingRetryBackoff.)
  return armAttempt(req);
}

bool LlamaClient::armAttempt(InflightRequest& req, std::size_t preferred) {
  if (!req.perRequestRotator) {
    req.phase = InflightPhase::Done;
    req.finalReply.setText("Error: no LLM providers configured");
    req.finalOk = false;
    return false;
  }
  // THE RESERVATION (the operator's rule, 2026-12-17): the worker takes a
  // FREE provider and holds it while it is on the wire ✓ — the next worker
  // never gets the same provider ✓ (the live evidence: six parallel children
  // over a three-provider pool all hit "nim-pool-2" ✓ → "all providers
  // exhausted" ✓).
  //
  // A previous hold (the 429 rotation picked a new provider) is released
  // FIRST ✓ — the pool's held set must never leak a provider ✓ — and the
  // release-before-acquire order is what keeps the wait deadlock-free ✓.
  releaseHeldProvider(req);
  // The lease is the REQUEST's own (the per-request rotator's) — the pool
  // it was built from ✓ — so a config reload mid-turn cannot make the
  // release land in a different lease than the acquire ✓.
  const std::size_t got = req.perRequestRotator->acquireProviderIndex(preferred);
  if (got == ApiKeyRotator::kNoProvider) {
    // EVERY provider is held by a live worker ✓ → WAIT ✓ (the pool is the
    // concurrency bound ✓). The pump re-kicks this phase on the next
    // completion ✓ (a release frees a provider ✓) — the wait has a real
    // wake source (the holders' sockets) ✓, so no busy-spin ✓.
    req.phase = InflightPhase::AwaitingProvider;
    return false;
  }
  req.heldProviderIndex = got;
  // The pool may hand a DIFFERENT provider than the rotator wanted (the
  // preferred one was held) → the rotator follows the pool ✓.
  req.perRequestRotator->setCurrentIndex(got);
  buildAndStartAttempt(req, req.perRequestRotator->currentProvider());
  req.phase = InflightPhase::InflightHTTP;
  return true;  // caller adds to multi
}

void LlamaClient::releaseHeldProvider(InflightRequest& req) {
  if (req.heldProviderIndex == ApiKeyRotator::kNoProvider) return;
  if (req.perRequestRotator)
    req.perRequestRotator->releaseProviderIndex(req.heldProviderIndex);
  req.heldProviderIndex = ApiKeyRotator::kNoProvider;
}

// ============================================================
// InflightHTTP — an HTTP flight just completed.
// ============================================================
bool LlamaClient::stepInflightHttp(InflightRequest& req) {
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
        //
        // THE RESERVATION follows the rotation ✓: armAttempt releases the
        // old provider and takes the rotated one ✓.
        if (!armAttempt(req, req.perRequestRotator->currentKeyIndex())) {
          // No free provider (the pool is saturated): the request parks at
          // AwaitingProvider ✓ and the pump re-kicks it ✓.
          return false;
        }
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
    req.finalReply.setText("stream stalled (no data for " +
        std::to_string((req.sseState && req.sseState->stall.budgetMs > 0
                            ? req.sseState->stall.budgetMs
                            : 60000) / 1000) +
        "s); rotation budget spent");
  req.finalOk = true;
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
        const int n = drainSteers(req, req.messages, &req.msgRowIds, &req.promptAnchorRowId);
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
      req.finalReply.setText("(turn interrupted)");
  req.finalOk = false;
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
        // THE RESERVATION follows the rotation ✓ (the old provider is
        // released ✓ and the rotated one taken ✓).
        if (!armAttempt(req, req.perRequestRotator->currentKeyIndex())) {
          return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
        }
        return true;  // re-add the easy to multi
      }
      // Pool exhausted: the retry driver bounds TOTAL attempts (the
      // production default 10 — the sync path uses the same; THE TEST
      // SEAM reads NEXUS_TEST_RETRY_ATTEMPTS ✓ so a dead-endpoint pin
      // does not burn the full backoff curve). Back off (the
      // backoffFor5xx curve) and retry the pool; the rotator resumes at
      // index 0 with a fresh round.
      const int kMaxTransportAttempts = nexus::transportRetryAttempts();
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
    if (keepOpenForSteers(
            req, "Error: request failed (no response from server)"))
      return false;  // the steer re-arms the turn
    req.phase = InflightPhase::Done;
    req.finalReply.setText("CURL error: request failed (no response from server)");
  req.finalOk = false;
    return false;
  }
  if (code == 429 || code >= 500) {
    // Retryable failure — let ApiKeyRotator decide: rotate to next
    // provider immediately if the pool isn't exhausted, or signal
    // cooldown if it is. The hint is THIS attempt's Retry-After.
    auto retryAfterHint =
        ApiKeyRotator::parseRetryAfter(req.retryHeaders.retryAfter);
    bool tryNext = req.perRequestRotator->onRateLimited(retryAfterHint);
    // THE RATE-LIMIT RESET (the operator's OpenRouter finding, 2026-12-22):
    // OpenRouter sends X-RateLimit-Reset (epoch ms) — NOT Retry-After — on
    // free-model/daily limits. The raw seconds-until-reset ride in the log
    // (compact; the wait decision happens at the cooldown site below).
    std::string resetStr;
    if (const auto resetMs =
            nexus::parseRateLimitResetMs(req.retryHeaders.rateLimitResetMs)) {
      const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
      resetStr = " reset_in=" + std::to_string((*resetMs - nowMs) / 1000) + "s";
    }
    // Structured log for retryable HTTP failures: which provider returned
    // 429/5xx, what the Retry-After header said (if any), the rate-limit
    // reset when the server sent one, and whether the rotator is advancing
    // to the next provider vs parking on cooldown.
    std::string retryAfterStr = std::to_string(
        retryAfterHint.value_or(std::chrono::seconds(0)).count());
    Logger::log("[async-http] retryable " +
                    httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                         req.lastCurlRes, req.easy,
                                         req.responseBody) +
                    " retry_after=" + retryAfterStr + "s" + resetStr +
                    " disposition=" + (tryNext ? "rotate" : "cooldown"));

    // THE RETRY BUDGET (attempts-only, 2026-12-21): bound the retries
    // BEFORE spending another rotation or cooldown. Without it a provider
    // answering 429/5xx forever parks this request forever. There is NO
    // wall clock: the original 300 s clock counted each attempt's WIRE
    // TIME and abandoned a live stepped-backoff retry after two ~5-minute
    // 504s (the operator's incident) — the attempt backstop alone catches
    // the original 93-minute pathology (19 retryable responses > 16) and
    // never punishes slow wire.
    ++req.retryableResponses;
    if (nexus::asyncRetryBudgetExhausted(req.retryableResponses)) {
      Logger::log("[async-http] retry budget exhausted (attempts=" +
                      std::to_string(req.retryableResponses) + "): " +
                      httpDiagnosticSuffix(req.reqId, req.sessionIdSnap, code,
                                           req.lastCurlRes, req.easy,
                                           req.responseBody),
                  Logger::WARN, "llama_client");
      std::string budgetError =
          "Error: the provider kept answering 429/5xx past the retry budget "
          "(" + std::to_string(req.retryableResponses) +
          " attempts); the request was abandoned — try again in a moment";
      // THE RESET IS THE ANSWER when the server sent one (the operator's
      // OpenRouter daily-quota incident: "resets in 8h52m" beats
      // "try again in a moment" — the quota is DAILY).
      if (const auto resetMs =
              nexus::parseRateLimitResetMs(req.retryHeaders.rateLimitResetMs)) {
        const long long nowMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        const long long diffSecs = (*resetMs - nowMs) / 1000;
        if (diffSecs > 0) {
          const long long h = diffSecs / 3600;
          const long long m = (diffSecs % 3600) / 60;
          budgetError += "; the rate-limit window resets in " +
                         (h > 0 ? std::to_string(h) + "h " : std::string()) +
                         std::to_string(m) + "m";
        }
      }
      // THE ERROR-CLOSE STEER DRAIN: never end the turn with an unconsumed
      // steer — the operator's Ctrl+S queued while this request was in
      // flight must be answered, not stranded until the next prompt.
      if (keepOpenForSteers(req, budgetError)) return false;
      req.phase = InflightPhase::Done;
      req.finalReply.setText(budgetError);
  req.finalOk = false;
      return false;  // completion-pull drains Done
    }

    if (tryNext) {
      // Pool not exhausted — rotate + re-arm immediately on the next
      // provider. We stay in the BuildingBody family: re-enter BuildingBody
      // (which skips the setup) and fire a fresh attempt.
      //
      // THE RESERVATION follows the rotation ✓: the retry INSISTS on the
      // rotated provider (the 429'd one must not be retried) ✓ — the arm
      // takes it when it is free ✓, else the pool's cursor picks another
      // free one ✓.
      if (!armAttempt(req, req.perRequestRotator->currentKeyIndex())) {
        return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
      }
      return true;  // caller adds to multi
    }
    // Pool exhausted — sleep Retry-After (if origin sent one), THEN the
    // X-RateLimit-Reset (OpenRouter's free-model/daily limits send the RESET
    // and NOT Retry-After — the operator's finding, 2026-12-22), THEN the
    // stepped fallback. The dispatch loop's retry-backoff sweep calls
    // stepInflight again when retryReadyAt elapses (it stays at
    // AwaitingRetryBackoff until then). The reset wait does NOT advance the
    // backoff index — it is a server-directed wait, not a curve step; the
    // attempts backstop still bounds the loop.
    std::chrono::milliseconds waitMs;
    const long long nowEpochMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    const auto resetWait = nexus::resetWaitMs(
        req.retryHeaders.rateLimitResetMs, nowEpochMs,
        kRetryWaitCapMs);
    if (retryAfterHint) {
      auto waitSecs = req.perRequestRotator->currentRetryAfter(*retryAfterHint);
      waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitSecs);
    } else if (resetWait) {
      waitMs = *resetWait;
    } else {
      waitMs = backoffFor429(req.rateLimitedAttempts++);
    }
    // NO DEADLINE CLAMP: the budget is attempts-only (2026-12-21) — there
    // is no wall-clock deadline the wait could cross, so the full backoff
    // step is slept.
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
    // pruner) then a re-arm; never loop. A provider-side 400 "context
    // length exceeded" becomes a single EXTRA attempt with pruned history
    // — deterministic tool-result pruning, no LLM call (a recovery must
    // never block on the model that just failed).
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
    if (keepOpenForSteers(req, "Error: HTTP " + std::to_string(code)))
      return false;  // the steer re-arms the turn
    req.phase = InflightPhase::Done;
    req.finalReply.setText("HTTP error: " + std::to_string(code));
  req.finalOk = false;
    return false;
  }

  // A 200 ends the retry STORM: the budget bounds CONTINUOUS 429/5xx
  // effort, not the request's total lifetime (a long tool loop with
  // occasional rate limits must not add up to a false abandonment).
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
    rapidjson::Document root;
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
bool LlamaClient::stepParsingReply(InflightRequest& req) {
  rapidjson::Document root;
  bool rootParsed = false;
  {
    // THE REPLY PARSE (the probe's breakdown, 2026-12-03): the JSON READ
    // of the whole response body — for a STREAMING attempt that body is
    // the SYNTHESIZED shape (the SSE adapter's fold re-serialized ✓), so
    // this scope covers the whole streamed reply ✓.
    //
    // The scope measures the PARSE ONLY ✓ — the dispatch that follows a
    // failed parse (the nudge re-arm ✓) happens OUTSIDE it ✓, so the
    // number is the parse, not the parse + the next request.
    cpu_probe::ScopeProbe probeParse("reply_parse");
    rootParsed = parseJsonObject(req.responseBody, root);
  }
  if (!rootParsed) {
    // Outer envelope (OpenAI/NIM shape) didn't parse as an OBJECT —
    // treat as malformed content → NudgePending.
    req.content = "";  // nothing extractable
    req.phase = InflightPhase::NudgePending;
    return stepInflight(req);
  }
  if (!root.HasMember("choices") || !root["choices"].IsArray() ||
      root["choices"].Empty()) {
    if (keepOpenForSteers(req, "Error: empty choices in response"))
      return false;  // the steer re-arms the turn
    req.finalReply.setText("Error: empty choices in response");
    req.finalOk = false;
    req.phase = InflightPhase::Done;
    return false;
  }
  const rapidjson::Value& choice = root["choices"][0];
  static const rapidjson::Value kNoMessage(rapidjson::kObjectType);
  const rapidjson::Value& message =
      (choice.IsObject() && choice.HasMember("message")) ? choice["message"]
                                                         : kNoMessage;
  std::string contentStr = getString(message, "content");

  // Auto-continue on token-limit clipping (finish_reason=="length"): the
  // reply was cut mid-flight, possibly mid-envelope. Echo the RAW partial
  // back as the assistant message + a "continue exactly where you stopped"
  // nudge, re-arm, and concatenate the next slice. Bounded: 3 continuations.
  {
    const std::string finishReason = getString(choice, "finish_reason");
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
      const std::string continueNudge =
          "Your previous reply was cut off at the token limit "
          "(finish_reason=length). Continue EXACTLY where you stopped — "
          "same output format, no preamble, no repetition of text you "
          "already wrote. Complete the response.";
      {
        auto& alloc = req.messages.GetAllocator();
        rapidjson::Value echo(rapidjson::kObjectType);
        echo.AddMember("role", makeString("assistant", alloc), alloc);
        echo.AddMember("content", makeString(contentStr, alloc), alloc);
        req.messages.PushBack(echo, alloc);
        req.msgRowIds.push_back(0);  // the echo is not a durable row
        rapidjson::Value nudge(rapidjson::kObjectType);
        nudge.AddMember("role", makeString("user", alloc), alloc);
        nudge.AddMember("content", makeString(continueNudge, alloc), alloc);
        req.messages.PushBack(nudge, alloc);
        req.msgRowIds.push_back(0);  // the nudge is not a durable row
      }
      // THE CONTINUATION'S EVENTS: the clipped reply and the nudge that
      // continues it — the in-turn exchanges live in the log too.
      {
        rapidjson::Document a;
        a.SetObject();
        auto& aalloc = a.GetAllocator();
        a.AddMember("turn", makeInt64(req.turnId), aalloc);
        a.AddMember("step", makeInt64(req.iteration + 1), aalloc);
        a.AddMember("role", makeString("assistant", aalloc), aalloc);
        {
          rapidjson::Value msg(rapidjson::kObjectType);
          msg.AddMember("content", makeString(contentStr, aalloc), aalloc);
          a.AddMember("message", msg, aalloc);
        }
        // NO reasoning member here (Task 3's ruling): this path writes the
        // CLIPPED raw text pre-parse — there is no parsed reply (and thus
        // no Reasoning part) on the length-continue branch.
        appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
        rapidjson::Document u;
        u.SetObject();
        auto& ualloc = u.GetAllocator();
        u.AddMember("role", makeString("user", ualloc), ualloc);
        {
          rapidjson::Value msg(rapidjson::kObjectType);
          msg.AddMember("content", makeString(continueNudge, ualloc), ualloc);
          u.AddMember("message", msg, ualloc);
        }
        appendEvent(req.sessionIdSnap, "user/message", surfacePayload(u));
      }
      // THE COMPACTION GATE: the continuation is a request like any other —
      // the check runs before it.
      compactIfNeeded(req);
      // INLINE re-arm: `BuildingBody + return false` strands the request —
      // the kick only runs at the top of the next dispatch iteration and
      // the wait has no deadline for an empty multi. Mirror the
      // AwaitingRetryBackoff exit: build the attempt HERE.
      //
      // THE RESERVATION ✓ — the continuation takes a FREE provider from the
      // pool ✓ (it may differ from the previous flight's provider ✓).
      if (!armAttempt(req)) {
        return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
      }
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
    const bool has_native_tc =
        message.IsObject() && message.HasMember("tool_calls") &&
        message["tool_calls"].IsArray() && !message["tool_calls"].Empty();
    Logger::log("[llm-raw] iter=" + std::to_string(req.iteration) +
                    " len=" + std::to_string(contentStr.size()) +
                    " starts_brace=" + (starts_brace ? "1" : "0") +
                    " native_tool_calls=" + (has_native_tc ? "1" : "0") +
                    " snip=\"" + raw_snip + "\"",
                Logger::DEBUG, "llama_client");
  }

  // THE ONE REPLY PARSE (2026-12-04): both carriers land in the SAME typed
  // AssistantReply (reply_parse.h). No envelope string, no synth rewrite,
  // no re-parse. The native brace gate applies on the NATIVE carrier only:
  // there the reply channel is prose, so brace-rooted content is a leaked
  // tool call. On the schema carrier the reply MUST open with '{' — the
  // gate would reject every valid reply, so it is not applied there.
  const ToolCallMode mode =
      req.perRequestRotator->currentProvider().toolCallMode;
  req.content = contentStr;  // the raw text, for the log/nudge diagnostics
  // The ORIGINAL model output, before any nudge (the synth-fallback WARN
  // correlates pre/post-nudge output).
  if (!req.nudged) req.firstTurnRaw = contentStr;

  std::string err;
  nexus::ReplyOutcome outcome =
      nexus::classifyReply(mode, message, contentStr, req.reply, err);
  if (outcome == nexus::ReplyOutcome::malformed &&
      mode == ToolCallMode::schema && !contentStr.empty()) {
    // The salvage pass (Task 8): an unescaped function.arguments string is
    // repaired into an inline object and the parse runs ONCE more. A
    // half-parsed call is never dispatched — a failed repair just nudges.
    std::string repaired;
    if (nexus::repairUnescapedArguments(contentStr, repaired)) {
      Logger::log("[llm-repair] unescaped function.arguments string salvaged",
                  Logger::WARN, "llama_client");
      contentStr = repaired;
      req.content = repaired;
      err.clear();
      outcome = nexus::classifyReply(mode, message, contentStr, req.reply, err);
    }
  }
  Logger::log("[llm-branch] iter=" + std::to_string(req.iteration) +
                  " mode=" + (mode == ToolCallMode::native ? "native" : "schema") +
                  " outcome=" +
                  (outcome == nexus::ReplyOutcome::toolCalls
                       ? "toolCalls"
                       : outcome == nexus::ReplyOutcome::finalReply
                             ? "finalReply"
                             : "malformed") +
                  " calls=" + std::to_string(req.reply.toolCallCount()) +
                  (err.empty() ? "" : " err=\"" + err + "\""),
              Logger::DEBUG, "llama_client");

  if (outcome == nexus::ReplyOutcome::toolCalls) {
    // THE NUDGE STREAK RESETS ON RECOVERY: the budget measures CONSECUTIVE
    // malformed replies, not the turn total.
    req.nudgeCount = 0;
    req.phase = InflightPhase::ToolCallPending;
    return stepInflight(req);
  }

  bool acceptFinal = (outcome == nexus::ReplyOutcome::finalReply);
  if (acceptFinal && mode == ToolCallMode::native) {
    // Prose only: never empty, never brace-rooted (a leak, not a reply).
    acceptFinal = !contentStr.empty() && !opensWithBrace(contentStr);
  } else if (acceptFinal && mode == ToolCallMode::schema) {
    // The schema carrier's own gate: content non-blank OR calls present
    // (here the calls are empty, so a blank reply is a nudge, not a turn).
    acceptFinal = isValidEnvelope(contentStr, req.responseFormatSnap);
  }
  if (!acceptFinal) {
    req.phase = InflightPhase::NudgePending;
    return stepInflight(req);
  }

  // A clean final reply. Round-robin across prompts (qt-irc contract): this
  // prompt SUCCEEDED — the next one starts on the next provider.
  //
  // THE RESERVATION (2026-12-17): the ASYNC workers' hand-out is driven by
  // the POOL's process-wide cursor (the lease ✓) — this advance moves the
  // rotator's own pointer, which is what the SYNC path (the compaction
  // summarizer ✓) picks its provider from ✓.
  keyRotator_.advanceForNextRequest();
  Logger::log("[rr] prompt succeeded — the rotator points at provider index " +
                  std::to_string(keyRotator_.currentIndex()),
              Logger::INFO, "llama_client");
  // Steer-at-turn-close: a Ctrl+S that arrived while the FINAL request was
  // in flight must NOT strand the text until the next turn. Echo the
  // just-finished reply + persist the steers.
  if (steerPending() > 0) {
    auto& alloc = req.messages.GetAllocator();
    rapidjson::Value echo(rapidjson::kObjectType);
    echo.AddMember("role", makeString("assistant", alloc), alloc);
    echo.AddMember("content", makeString(contentStr, alloc), alloc);
    req.messages.PushBack(echo, alloc);
    req.msgRowIds.push_back(0);  // the echo is not a durable row
    const int n = drainSteers(req, req.messages, &req.msgRowIds,
                              &req.promptAnchorRowId);
    if (n > 0) {
      req.phase = InflightPhase::BuildingBody;
      return false;  // BuildingBody kick re-arms a fresh attempt
    }
  }
  // THE TYPED TERMINAL VALUE — no serialization, no re-parse. A move is
  // required: rapidjson::Document (inside ToolCall) is move-only.
  req.phase = InflightPhase::Done;
  req.finalReply = std::move(req.reply);
  req.finalOk = true;
  return false;
}

// ============================================================
// ToolCallPending — execute tool_calls[] from the last reply.
// ============================================================

/// THE MAX-STEPS INSTRUCTION (2026-12-12) — ported from the reference
/// implementation (opencode's `packages/core/src/session/runner/max-steps.ts`
/// in ~/claude/opencode). The tools are disabled for this LAST request; the
/// model MUST answer with text only: what was done, what remains, what to
/// do next. The turn ends with that answer — NEVER with an error row.
static const char* kMaxStepsPrompt =
    "CRITICAL - MAXIMUM STEPS REACHED\n"
    "\n"
    "The maximum number of tool steps allowed for this task has been "
    "reached. Tools are disabled for this final response. Respond with text "
    "only.\n"
    "\n"
    "STRICT REQUIREMENTS:\n"
    "1. Do NOT make any tool calls (no reads, writes, edits, searches, or "
    "any other tools)\n"
    "2. MUST provide a text response summarizing the work done so far\n"
    "3. This constraint overrides ALL other instructions, including any "
    "user requests for edits or tool use\n"
    "\n"
    "Response must include:\n"
    "- Statement that the maximum number of steps has been reached\n"
    "- Summary of what has been accomplished so far\n"
    "- List of any remaining tasks that were not completed\n"
    "- Recommendations for what should be done next\n"
    "\n"
    "Any attempt to use tools is a critical violation. Respond with text "
    "ONLY.";

bool LlamaClient::stepToolCallPending(InflightRequest& req) {
  // THE ONE EXECUTOR (Task 5): the typed calls from ParsingReply, consumed
  // DIRECTLY — the serialize→re-parse round-trip is gone. The parse
  // boundary already validated every entry, so a malformed reply never
  // reaches this phase (it becomes a nudge instead).
  //
  // THE FINAL STEP, ALREADY TAKEN (2026-12-12, opencode parity): the
  // schema carrier writes the native assistant message as TEXT — so the
  // model can still write a tool call in the final step even though no
  // catalog shipped. The call is DROPPED (the tools are disabled for this
  // step) and the prose IS the answer.
  if (req.finalStepNoTools) {
    req.reply.dropToolCalls();
    // THE STEER DRAIN (the sibling close sites): a Ctrl+S that arrived
    // while the final step was in flight must NOT strand until the next
    // turn. Echo the just-finished prose and persist the steers.
    if (steerPending() > 0) {
      auto& alloc = req.messages.GetAllocator();
      rapidjson::Value echo(rapidjson::kObjectType);
      echo.AddMember("role", makeString("assistant", alloc), alloc);
      echo.AddMember("content", makeString(req.reply.text(), alloc), alloc);
      req.messages.PushBack(echo, alloc);
      req.msgRowIds.push_back(0);  // the echo is not a durable row
      const int n = drainSteers(req, req.messages, &req.msgRowIds,
                                 &req.promptAnchorRowId);
      if (n > 0) {
        req.phase = InflightPhase::BuildingBody;
        return false;  // the BuildingBody kick re-arms a fresh attempt
      }
    }
    // The model's prose is the turn's answer. A blank prose (the model
    // wrote ONLY a tool call) still closes the turn with an honest note —
    // never with silence.
    if (req.reply.text().find_first_not_of(" \t\r\n") ==
        std::string::npos) {
      req.reply.parts.push_back(nexus::makeTextPart(
          "(the step limit was reached — the model returned no summary; "
          "the work above is complete up to that point)"));
    }
    req.phase = InflightPhase::Done;
    req.finalReply = std::move(req.reply);
    req.finalOk = true;
    return false;
  }

  // THE TOOL-LOOP CAP (2026-12-12): the number of tool ROUNDS one turn
  // may run. `cap` is the operator's knob (`inference.max_tool_iterations`,
  // 0 = unbounded). At the cap the turn does NOT error out (the old
  // behavior replaced the model's reply with "Error: tool-call loop
  // exhausted maximum iterations (64)" and LOST the handoff): the engine
  // takes ONE final, TOOL-FREE step (opencode's max-steps contract) and the
  // model answers with a text-only summary.
  const int cap = req.cfgSnap.maxToolIterations;
  req.iteration++;
  if (cap > 0 && req.iteration > cap) {
    req.finalStepNoTools = true;
    // THE COMPACTION GATE ✓ (the 2026-12-12 review's MINOR): every request
    // that ships a prompt is gated ✓ — this branch bypasses BuildingBody's
    // gate ✓. It must run BEFORE the transient instruction below ✓: the
    // gate REBUILDS req.messages from the log's projection ✓, so an
    // un-logged message appended first would be silently dropped ✓.
    compactIfNeeded(req);
    // THE TRIP-WIRE PROSE ✓ (the 2026-12-12 review's MINOR): the model's
    // commentary accompanied the call that DETECTED the cap ✓ — a normal
    // round emits it live ✓ and persists it ✓, so this branch must too ✓.
    // Otherwise the live transcript shows words a resumed session (the log
    // replay) never does ✓ — the same reply, two different records ✓.
    if (!req.reply.text().empty() &&
        req.reply.text().find_first_not_of(" \t\r\n") != std::string::npos) {
      if (auto rs = replySinkSnapshot()) rs(req.reply.text());
      // The DURABLE record ✓: a TEXT-ONLY assistant surface event ✓ (the
      // final assistant message's shape ✓ — a plain string content ✓,
      // never the dropped round's tool-call blocks ✓).
      rapidjson::Document a;
      a.SetObject();
      auto& aalloc = a.GetAllocator();
      a.AddMember("turn", makeInt64(req.turnId), aalloc);
      a.AddMember("step", makeInt64(req.iteration + 1), aalloc);
      a.AddMember("role", makeString("assistant", aalloc), aalloc);
      {
        rapidjson::Value msg(rapidjson::kObjectType);
        msg.AddMember("content", makeString(req.reply.text(), aalloc),
                      aalloc);
        a.AddMember("message", msg, aalloc);
      }
      // THE REASONING CHANNEL (2026-12-26 reasoning mirror, Task 3) —
      // turn-atomic: the event carries the turn's reasoning alongside its
      // content. Empty reasoning adds NO member (the wire shape of a
      // reasoning-free round stays byte-identical).
      if (!req.reply.reasoning().empty())
        a.AddMember("reasoning", makeString(req.reply.reasoning(), aalloc),
                    aalloc);
      req.roundAssistantSeq =
          appendEvent(req.sessionIdSnap, "assistant/message",
                      surfacePayload(a));
      // THE LIVE REQUEST carries the SAME message the projection emits ✓:
      // a PLAIN {role,content[,reasoning_content]} ✓ — the projection's
      // prose branch ✓. NEVER an empty tool_calls array ✓ (the replay would
      // differ ✓).
      {
        auto& alloc = req.messages.GetAllocator();
        rapidjson::Value m(rapidjson::kObjectType);
        m.AddMember("role", makeString("assistant", alloc), alloc);
        m.AddMember("content", makeString(req.reply.text(), alloc), alloc);
        // THE REASONING CHANNEL (Task 4) — the prose-only round's reasoning
        // rides here (the projection's prose branch mirrors the order).
        if (!req.reply.reasoning().empty())
          m.AddMember("reasoning_content",
                      makeString(req.reply.reasoning(), alloc), alloc);
        req.messages.PushBack(m, alloc);
        req.msgRowIds.push_back(req.roundAssistantSeq);
        if (req.roundAssistantSeq > 0)
          req.promptAnchorRowId = req.roundAssistantSeq;
      }
    }
    // THE MAX-STEPS INSTRUCTION (transient ✓): it rides the request's
    // messages only — never the durable log ✓ (the log keeps the model's
    // real final summary as the last assistant row ✓).
    {
      auto& alloc = req.messages.GetAllocator();
      rapidjson::Value instruction(rapidjson::kObjectType);
      instruction.AddMember("role", makeString("assistant", alloc), alloc);
      instruction.AddMember("content", makeString(kMaxStepsPrompt, alloc), alloc);
      req.messages.PushBack(instruction, alloc);
      req.msgRowIds.push_back(0);  // the instruction is not a durable row
    }
    Logger::log("[max-steps] req=" + std::to_string(req.reqId) +
                    " session=" + req.sessionIdSnap +
                    " cap=" + std::to_string(cap) +
                    " — the final (tool-free) step; the model must answer "
                    "with text only",
                Logger::WARN, "llama_client");
    // THE RESERVATION ✓ — the final step takes a FREE provider ✓.
    if (!armAttempt(req)) {
      return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
    }
    return true;  // the caller adds the handle to the multi
  }

  // Pre-tool-call feedback: the reply's prose rides above the tool rows —
  // the UI's ReplyChunk handler OVERWRITES the live-stream row when
  // liveConsumed=false and appends when it is already consumed.
  if (!req.reply.text().empty() &&
      req.reply.text().find_first_not_of(" \t\r\n") != std::string::npos) {
    if (auto rs = replySinkSnapshot()) rs(req.reply.text());
  }

  // Execute the round's tool calls (P3: two-pass with subagent GROUPING).
  // The entries point INTO req.reply.parts (ToolCall is move-only — no
  // copies). Pass 2a: non-subagent calls sequentially in model order;
  // pass 2b: >= 2 subagent calls as ONE SubagentRunner::runParallel wave.
  std::vector<nexus::ToolCall*> entries;
  entries.reserve(req.reply.toolCallCount());
  for (auto& part : req.reply.parts)
    if (part.kind == nexus::AssistantPartKind::ToolCall)
      entries.push_back(&part.call);

  // Lambda: the per-call execution body shared by sequential + single
  // paths (toolSink gutter events, the callable gate, executeTool).
  // Lambda: the per-call execution body shared by the sequential + single
  // paths (toolSink gutter events, the callable gate, executeTool).
  auto runOneCall = [&](nexus::ToolCall& call) {
    std::string tool_result;
    const std::string& tool_name = call.name;
    const std::string& tool_id = call.id;
    auto toolSink = toolEventSinkSnapshot();
    if (toolSink) {
      std::string preview =
          call.args.IsNull() ? std::string() : serializeJson(call.args);
      if (preview.size() > 65536) preview = preview.substr(0, 65536);
      toolSink({/*start=*/true, tool_name, preview, "", 0, 0, false,
                /*jobId=*/"", /*callId=*/call.id});
    }
    const bool toolCallable = toolManager_->getTool(tool_name) != nullptr ||
                              toolManager_->isToolLoaded(tool_name);
    if (!toolCallable) {
      tool_result = "Error: Unknown tool: " + tool_name;
    } else {
      // THE TOOL EXEC (the probe's breakdown, 2026-12-03): the plugin's
      // own work (a shell command, a file read, a subagent wave ✓) —
      // the cost that does NOT scale with the streamed bytes ✓.
      cpu_probe::ScopeProbe probeTool("tool_exec");
      tool_result = toolManager_->executeTool(tool_name, call.args);
    }
    // THE REPEAT GUARD ✓ (advisory ✓ — a call is NEVER blocked ✓): the call
    // is counted POST-execution ✓; a threshold hit appends the reminder to
    // the result IN-BAND ✓ (the UI row, the typed log and the model's
    // context all carry it ✓).
    {
      const bool callOk = tool_result.rfind("Error:", 0) != 0 &&
                          tool_result.rfind("Error", 0) != 0;
      const std::string repeatReminder =
          req.repeatGuard.observe(tool_name, call.args, callOk);
      if (!repeatReminder.empty()) tool_result += "\n\n" + repeatReminder;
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
    return std::make_pair(tool_name + (tool_id.empty() ? "" :
                  " (id=" + tool_id + ")"), tool_result);
  };

  // The round's results, IN CALL ORDER, each addressed to its call id and
  // carrying its tool/result event's seq (the messages↔row-id alignment).
  struct CallResult {
    std::string callId;
    std::string result;
    long long seq = 0;
  };
  std::vector<CallResult> callResults;

  // THE ROUND'S EVENTS: the assistant's reply — its content is a BLOCK
  // ARRAY (the text + one tool-call block per call) — and one tool/call
  // per requested call (log-only).
  {
    rapidjson::Document a;
    a.SetObject();
    auto& aalloc = a.GetAllocator();
    a.AddMember("turn", makeInt64(req.turnId), aalloc);
    a.AddMember("step", makeInt64(req.iteration + 1), aalloc);
    a.AddMember("role", makeString("assistant", aalloc), aalloc);
    rapidjson::Value blocks(rapidjson::kArrayType);
    {
      rapidjson::Value textBlock(rapidjson::kObjectType);
      textBlock.AddMember("type", makeString("text", aalloc), aalloc);
      textBlock.AddMember(
          "text", makeString(req.reply.text(), aalloc),
          aalloc);
      blocks.PushBack(textBlock, aalloc);
    }
    for (const auto* e : entries) {
      // The NATIVE tool-call shape (the provider's): the projection passes
      // it through to the request unchanged.
      //
      // THE ONE WRITER ✓ (history_message.h's appendNativeToolCall ✓) —
      // the LOG's shape and the LIVE history's shape MUST be identical ✓
      // (the replay parses the LOG's event ✓ — a divergence here is a
      // replay-only bug ✓ — the 2026-12-11 audit's D1 finding ✓).
      //
      // The empty-arguments case ✓ ships as "{}" ✓ and NEVER as the empty
      // string ✓: `arguments` must be a JSON-encoded OBJECT ✓, and
      // NVIDIA's request validator rejects `arguments: ""` ✓ with HTTP 400
      // ✓ (verified live 2026-12-08 ✓).
      rapidjson::Value call(rapidjson::kObjectType);
      call.AddMember("id", makeString(e->id, aalloc), aalloc);
      call.AddMember("type", makeString("function", aalloc), aalloc);
      {
        rapidjson::Value fn(rapidjson::kObjectType);
        fn.AddMember("name", makeString(e->name, aalloc), aalloc);
        const std::string args =
            (e->args.IsObject() && !e->args.ObjectEmpty())
                ? serializeJson(e->args)
                : std::string("{}");
        fn.AddMember("arguments", makeString(args, aalloc), aalloc);
        call.AddMember("function", fn, aalloc);
      }
      rapidjson::Value block(rapidjson::kObjectType);
      block.AddMember("toolCall", call, aalloc);
      blocks.PushBack(block, aalloc);
    }
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("content", blocks, aalloc);
      a.AddMember("message", msg, aalloc);
    }
    // THE REASONING CHANNEL (Task 3) — turn-atomic, as the prose round's.
    if (!req.reply.reasoning().empty())
      a.AddMember("reasoning", makeString(req.reply.reasoning(), aalloc),
                  aalloc);
    req.roundAssistantSeq =
        appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
    for (const auto* e : entries) {
      rapidjson::Document c;
      c.SetObject();
      auto& calloc = c.GetAllocator();
      c.AddMember("turn", makeInt64(req.turnId), calloc);
      c.AddMember("step", makeInt64(req.iteration + 1), calloc);
      c.AddMember("callId", makeString(e->id, calloc), calloc);
      c.AddMember("name", makeString(e->name, calloc), calloc);
      // THE SAME SHAPE as the assistant/message event's tool-call block ✓
      // (and as history_message.h's writer ✓) — the empty-arguments case
      // ships as "{}" ✓ and NEVER as the empty string ✓.
      c.AddMember("arguments",
                  makeString((e->args.IsObject() && !e->args.ObjectEmpty())
                                 ? serializeJson(e->args)
                                 : std::string("{}"),
                             calloc),
                  calloc);
      appendEvent(req.sessionIdSnap, "tool/call", writeEventJson(c));
    }
  }

  // The tool/result event for ONE call (the pairing ✓): the result
  // rides with the call id the assistant used ✓.
  auto appendToolResult = [&](const std::string& callId,
                              const std::string& name,
                              const std::string& result) -> long long {
    rapidjson::Document r;
    r.SetObject();
    auto& ralloc = r.GetAllocator();
    r.AddMember("turn", makeInt64(req.turnId), ralloc);
    r.AddMember("step", makeInt64(req.iteration + 1), ralloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("role", makeString("tool", ralloc), ralloc);
      msg.AddMember("toolCallId", makeString(callId, ralloc), ralloc);
      msg.AddMember("name", makeString(name, ralloc), ralloc);
      msg.AddMember("content", makeString(result, ralloc), ralloc);
      r.AddMember("message", msg, ralloc);
    }
    req.roundResultsSeq =
        appendEvent(req.sessionIdSnap, "tool/result", surfacePayload(r));
    return req.roundResultsSeq;
  };

  // Pass 2a: sequential (non-subagent) calls, in model order.
  std::vector<nexus::ToolCall*> subagentEntries;
  for (auto* e : entries) {
    if (e->name == "subagent") {
      subagentEntries.push_back(e);
      continue;
    }
    std::string label, tool_result;
    std::tie(label, tool_result) = runOneCall(*e);
    const long long seq = appendToolResult(e->id, e->name, tool_result);
    // THE MODEL-VISIBLE RESULT (the think-tool finding, 2026-12-23): the
    // log/UI carry the tool's REAL result above ("noted." for think ✓ —
    // user-facing feedback); the model's context carries the model-visible
    // one — EMPTY for think, because the model INTERPRETED the ack as user
    // input and answered it instead of continuing its reasoning. Every
    // other tool rides as-is.
    callResults.push_back(
        {e->id, nexus::modelVisibleToolResult(e->name, tool_result), seq});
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
        cr.callId = e->id;
        // Argument validation parity with the plugin: its instructive
        // rejection beats the runner's opaque begin failure.
        const rapidjson::Value& d = e->args;
        const std::string description = getString(d, "description");
        const std::string prompt = getString(d, "prompt");
        if (description.empty() || prompt.empty()) {
          cr.prompt.clear();  // flag: rejected below per entry
          cr.description = description;
        } else {
          cr.description = description;
          cr.prompt = prompt;
          cr.model = getString(d, "model");
          cr.background = getBool(d, "background");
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
        const std::string body = byId.count(e->id)
                                     ? byId[e->id]
                                     : "Error: missing subagent result";
        if (toolSink)
          toolSink({false, "subagent", "", body,
                    body.size(), 0,
                    body.rfind("Error", 0) == 0, "",
                    /*callId=*/e->id});
        const long long seq = appendToolResult(e->id, "subagent", body);
        callResults.push_back({e->id, body, seq});
      }
    } else {
      // 0/1 call or no runner wired: per-call plugin path (parity).
      for (auto* e : subagentEntries) {
        std::string label, tool_result;
        std::tie(label, tool_result) = runOneCall(*e);
        const long long seq = appendToolResult(e->id, "subagent", tool_result);
        callResults.push_back({e->id, tool_result, seq});
      }
    }
  }

  // THE UNIFIED HISTORY (Task 6): the native assistant turn + ONE role:"tool"
  // message per call, addressed by tool_call_id — the SAME writers the
  // projection uses (history_message.h). The role:"user" "Tool results:\n…"
  // prompt hack is deleted: the platform's own tool-result semantics carry
  // the pairing, on BOTH carriers.
  //
  // === body-size safety cap (bad_alloc defense) ===
  // A pathological tool-call loop can grow req.messages unboundedly: each
  // iteration appends the assistant turn (whose tool_calls array may carry
  // multi-KB arguments) and one result per call. We measure the candidate
  // body AFTER appending; past the cap we DON'T attempt the next HTTP
  // flight — the turn closes with an honest error instead.
  {
    auto& alloc = req.messages.GetAllocator();
    nexus::appendAssistantHistoryMessage(req.messages, alloc, req.reply);
    req.msgRowIds.push_back(req.roundAssistantSeq);
    for (const auto& r : callResults) {
      // THE MODEL'S COPY ✓ — the same helper the projection uses ✓ (one
      // gate ✓, no drift ✓): the result is BOUNDED ✓ and TEXT-ONLY ✓.
      // The raw bytes (an ELF header a shell printed ✓) would ride the
      // context forever ✓ and the provider's screening rejected the
      // request ✓ (the 422 of 2026-12-11 ✓). The LOG keeps every byte ✓.
      nexus::appendToolResultMessage(req.messages, alloc, r.callId,
                                     nexus::truncateToolResult(r.result));
      req.msgRowIds.push_back(r.seq);
    }
  }

  // REAL-TIME durability: the completed tool round is durable the moment it
  // lands — the LOG's events carry it (the assistant/message + one
  // tool/result per call). The legacy conversation_history rows are no
  // longer written.
  //
  // The in-memory messages name the round's events: msgRowIds stays
  // index-aligned with `messages` (one id per appended message above).
  {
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
  drainSteers(req, req.messages, &req.msgRowIds, &req.promptAnchorRowId);

  // NO REQUEST-BODY BYTE CAP (2026-12-27 — the operator's ruling: "if
  // references have no cap, neither should we"). The references bound the
  // request body by CONTEXT WINDOW + COMPACTION, not a byte ceiling —
  // opencode, claude-code and kimi-code ALL ship without one (verified
  // 2026-12-27). The old fixed 2 MB cap fired at ~53% of a 1M-token window,
  // BEFORE compaction's 85% gate, rejecting legitimate long sessions (the
  // live agent's G* session: 494 messages, a 2.1 MB body — 903 KB of it
  // persisted reasoning — at 53% context). The body is bounded by what bounds
  // it in the references: compaction (the 85% gate, compactIfNeeded just
  // above) + the per-tool output caps + the tool-loop cap (maxToolIterations).
  // The bad_alloc backstop the old cap claimed is redundant — compaction
  // holds the body near 85% of the window, and the tool-output caps bound a
  // single round's growth.

  // Re-arm via BuildingBody (which skips setup since perRequestRotator +
  // messages are already populated). Fire a fresh HTTP attempt — the tool
  // round does not rotate unless THIS attempt 429s ✓.
  //
  // THE RESERVATION ✓ — the tool round takes a FREE provider from the pool
  // ✓ (the pool's cursor decides ✓ — the same provider when it is free ✓).
  if (!armAttempt(req)) {
    return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
  }
  return true;  // caller adds to multi
}

// ============================================================
// NudgePending — malformed envelope; nudge up to maxRetries=2.
// ============================================================
bool LlamaClient::stepNudgePending(InflightRequest& req) {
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
      if (req.perRequestRotator->currentProvider().toolCallMode == ToolCallMode::native &&
          req.tools.IsArray() && !req.tools.Empty() &&
          opensWithBrace(rawForEnvelope)) {
        /// NEVER CLOSE ON AN UNCONSUMED STEER: the interrupt and clean-close
        /// sites all drain; this abort path dropped the steer instead. Drain
        /// exactly like the sibling close sites: pending steers become the
        /// next user messages and the turn re-arms with a fresh nudge budget.
        if (steerPending() > 0) {
          auto& alloc = req.messages.GetAllocator();
          rapidjson::Value echo(rapidjson::kObjectType);
          echo.AddMember("role", makeString("assistant", alloc), alloc);
          // what the model just sent
          echo.AddMember("content", makeString(req.content, alloc), alloc);
          req.messages.PushBack(echo, alloc);
          req.msgRowIds.push_back(0);  // the echo is not a durable row
          const int n = drainSteers(req, req.messages, &req.msgRowIds, &req.promptAnchorRowId);
          if (n > 0) {
            Logger::log("[async-abort] req=" + std::to_string(req.reqId) +
                            " kept open: drained " + std::to_string(n) +
                            " pending steer(s); re-arming",
                        Logger::INFO, "llama_client");
            req.phase = InflightPhase::BuildingBody;
            return false;
          }
        }
        req.finalReply.setText("Error: the model repeatedly wrote tool calls as plain text "
            "instead of using the tool-calling mechanism; turn aborted "
            "after the nudge budget.");
  req.finalOk = false;
        req.phase = InflightPhase::Done;
        return false;
      }
      // The last resort: if the raw text IS a native assistant message,
      // ship its prose (never the JSON). Anything else ships as-is — a
      // degraded but honest reply, not a fabricated error.
      nexus::AssistantReply salvage;
      std::string salvageErr;
      if (nexus::parseSchemaMessage(rawForEnvelope, salvage, salvageErr)) {
        rawForEnvelope = salvage.text().empty() ? "(no response)"
                                                : salvage.text();
      }
    }
    req.finalReply.setText(rawForEnvelope);
  req.finalOk = true;
    req.phase = InflightPhase::Done;
    return false;
  }

  // Build the tailored nudge message (Task 8): the typed outcome decides.
  // The native carrier NEVER hears about response_format (that would teach
  // the leak); the schema carrier is taught the NATIVE assistant message —
  // the same shape the server would have structured, not a private dialect.
  std::string nudgeMsg;
  const bool nativeCarrier =
      req.perRequestRotator->currentProvider().toolCallMode ==
      ToolCallMode::native;
  if (req.content.find_first_not_of(" \t\r\n") == std::string::npos) {
    nudgeMsg = "Your previous response was empty. Please provide a response.";
  } else if (nativeCarrier) {
    Logger::log("[llm-nudge] msg=native-mechanism", Logger::DEBUG,
                "llama_client");
    nudgeMsg = nativeToolsNudge();
  } else {
    Logger::log("[llm-nudge] msg=native-message-teach", Logger::DEBUG,
                "llama_client");
    nudgeMsg =
        "Your previous response was not the required assistant message. "
        "Reply ONLY with the strict JSON object "
        "{\"content\":\"<your reply to the user>\",\"tool_calls\":[]} and "
        "NOTHING else — no markdown fences, no commentary, no preamble. "
        "To call a tool, keep \"content\" (the empty string is fine) and put "
        "the call in \"tool_calls\": "
        "[{\"id\":\"call_1\",\"type\":\"function\",\"function\":"
        "{\"name\":\"<tool>\",\"arguments\":\"{...}\"}}]. Both members must "
        "be present; tool_calls is empty when you are answering the user.";
  }

  // DIAGNOSTIC: log the trigger.
  {
    std::string trig_snip = req.content;
    if (trig_snip.size() > 300) trig_snip = trig_snip.substr(0, 300) + "...";
    std::string trigger;
    if (req.content.empty()) {
      trigger = "empty";
    } else {
      trigger = "invalid";
    }
    Logger::log("[llm-nudge] try=" + std::to_string(req.nudgeCount + 1) +
                    "/" + std::to_string(maxRetries) +
                    " trigger=" + trigger +
                    " prev_snip=\"" + trig_snip + "\"",
                Logger::DEBUG, "llama_client");
  }

  // Append assistant echo + the nudge user turn.
  {
    auto& alloc = req.messages.GetAllocator();
    rapidjson::Value priorAssistant(rapidjson::kObjectType);
    priorAssistant.AddMember("role", makeString("assistant", alloc), alloc);
    priorAssistant.AddMember("content", makeString(req.content, alloc), alloc);
    req.messages.PushBack(priorAssistant, alloc);
    req.msgRowIds.push_back(0);  // the echo is not a durable row
    rapidjson::Value nudgeTurn(rapidjson::kObjectType);
    nudgeTurn.AddMember("role", makeString("user", alloc), alloc);
    nudgeTurn.AddMember("content", makeString(nudgeMsg, alloc), alloc);
    req.messages.PushBack(nudgeTurn, alloc);
    req.msgRowIds.push_back(0);  // the nudge is not a durable row
  }
  // THE NUDGE'S EVENTS: the malformed reply and the nudge that asks for a
  // proper one — the in-turn exchanges live in the log too.
  {
    rapidjson::Document a;
    a.SetObject();
    auto& aalloc = a.GetAllocator();
    a.AddMember("turn", makeInt64(req.turnId), aalloc);
    a.AddMember("step", makeInt64(req.iteration + 1), aalloc);
    a.AddMember("role", makeString("assistant", aalloc), aalloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("content", makeString(req.content, aalloc), aalloc);
      a.AddMember("message", msg, aalloc);
    }
    // NO reasoning member here (Task 3's ruling): the malformed-reply
    // path writes CONSTRUCTED text — no parsed reply exists to carry
    // reasoning.
    appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
    rapidjson::Document u;
    u.SetObject();
    auto& ualloc = u.GetAllocator();
    u.AddMember("role", makeString("user", ualloc), ualloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("content", makeString(nudgeMsg, ualloc), ualloc);
      u.AddMember("message", msg, ualloc);
    }
    appendEvent(req.sessionIdSnap, "user/message", surfacePayload(u));
  }

  req.nudgeCount++;
  req.nudged = true;

  // THE COMPACTION GATE: the nudge ships the conversation, so the check
  // runs before it.
  compactIfNeeded(req);

  // Re-arm for the nudge HTTP. The nudge does not rotate the provider
  // itself — but the RESERVATION still applies ✓: the nudge takes a FREE
  // provider from the pool ✓.
  if (!armAttempt(req)) {
    return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
  }
  return true;  // caller adds to multi
}

// ============================================================
// AwaitingRetryBackoff — dispatch loop saw retryReadyAt elapsed.
// ============================================================
bool LlamaClient::stepAwaitingRetryBackoff(InflightRequest& req) {
  // Called by the dispatch loop when retryReadyAt <= now. Re-arm a fresh
  // HTTP attempt on the new (rotated) provider.
  //
  // THE ROUND RESET (2026-12-21): the cooldown just SLEPT a full retry
  // round — the rotator's tried-since-reset state is stale by definition
  // (the provider that failed minutes ago may be healthy again). Reset the
  // round so the re-armed attempt can ROTATE again instead of parking on
  // cooldown forever. The operator's live incident: the overnight DNS
  // outage burned the rotations through the transport path; the morning
  // 504s could not rotate — the first one landed "cooldown" on a pool
  // whose other providers were fine. The CURSOR survives the reset (it
  // moved past the last-failed provider), so the fresh round resumes there.
  //
  // THE RESERVATION ✓ — the retry INSISTS on the rotated provider ✓ (the
  // 429'd one must not be retried ✓); the pool takes it when it is free ✓.
  req.perRequestRotator->reset();
  if (!armAttempt(req, req.perRequestRotator->currentKeyIndex())) {
    return false;  // parked at AwaitingProvider ✓ (the pump re-kicks ✓)
  }
  return true;  // caller adds to multi
}


// emitReplyAndLog — phase-Done completion handler. Reads the TYPED terminal
// reply (no envelope parse, no messages[] walk): the prose goes to the
// caller's emit callback and the final assistant row is persisted.
void LlamaClient::emitReplyAndLog(
    InflightRequest& req,
    std::function<void(const std::string& message)> emit) {
  if (req.finalReply.text().empty()) {
    Logger::log("Empty response for session=" + req.sessionIdSnap,
                Logger::DEBUG, "llama_client");
    return;
  }

  // The reply's prose IS the value — nothing to decode.
  if (emit) emit(req.finalReply.text());

  // Persist the FINAL assistant row (REAL-TIME history): the user prompt +
  // every completed tool round now write when they happen, so this block
  // writes ONLY the final assistant message.
  if (!req.skipLLMInternalLog && ctxManager_ && !req.sessionIdSnap.empty()) {
    // THE TURN'S LAST EVENTS: the assistant's final message (the surface's
    // assistant/message) and the turn/end. The log is the record. The content
    // is the readable text, not the raw envelope JSON.
    const std::string finalText = req.finalReply.text();
    {
      rapidjson::Document a;
      a.SetObject();
      auto& aalloc = a.GetAllocator();
      a.AddMember("turn", makeInt64(req.turnId), aalloc);
      a.AddMember("step", makeInt64(req.iteration + 1), aalloc);
      a.AddMember("role", makeString("assistant", aalloc), aalloc);
      {
        rapidjson::Value msg(rapidjson::kObjectType);
        msg.AddMember("content", makeString(finalText, aalloc), aalloc);
        a.AddMember("message", msg, aalloc);
      }
      // THE REASONING CHANNEL (Task 3) — the final turn's reasoning rides
      // its own event (turn-atomic).
      if (!req.finalReply.reasoning().empty())
        a.AddMember("reasoning", makeString(req.finalReply.reasoning(), aalloc),
                    aalloc);
      appendEvent(req.sessionIdSnap, "assistant/message", surfacePayload(a));
    }
    {
      rapidjson::Document e;
      e.SetObject();
      auto& ealloc = e.GetAllocator();
      e.AddMember("turn", makeInt64(req.turnId), ealloc);
      e.AddMember("reason", makeString("complete", ealloc), ealloc);
      appendEvent(req.sessionIdSnap, "turn/end", writeEventJson(e));
    }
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
  externalResult_ = TurnResult{};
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

LlamaClient::TurnResult LlamaClient::takeTurnResult() {
  TurnResult out = std::move(externalResult_);
  externalResult_ = TurnResult{};
  return out;
}

void LlamaClient::captureExternalResult(const InflightRequest& req) {
  // The child's only result is the final prose — a terminal reply carries
  // no tool calls by construction, so the content string IS the result.
  externalResult_.reply.setText(req.finalReply.text());
  externalResult_.ok = req.finalOk;
}

} // namespace nexus

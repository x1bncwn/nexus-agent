#include "config.h"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include "core/json_util.h"
#include "core/logger.hpp"
#include "core/provider_pool.h"  // isGeneralPoolRole (the role_models application)

#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/rapidjson_adapter.hpp>
#include <valijson/validation_results.hpp>
#include <valijson/validator.hpp>
#endif

namespace agent {

namespace {

/// Read the tool_call_mode knob. An unknown value is a WARN + the native
/// fallback, never a throw and never a load failure (a typo must not take
/// the whole rotation down). `fallback` is the inherited rotation-wide mode.
nexus::ToolCallMode readToolCallMode(const rapidjson::Value& obj,
                                     nexus::ToolCallMode fallback) {
  const std::string mode = nexus::getString(obj, "tool_call_mode");
  if (mode.empty()) return fallback;
  if (mode == "native") return nexus::ToolCallMode::native;
  if (mode == "schema") return nexus::ToolCallMode::schema;
  Logger::log("unknown tool_call_mode '" + mode +
                  "' — falling back to 'native'",
              Logger::WARN, "config");
  return nexus::ToolCallMode::native;
}

/// The pre-2026-12 key, still honored so a stale local config keeps loading:
/// send_native_tools true → native, false → schema. An explicit
/// tool_call_mode always wins over this legacy mapping.
nexus::ToolCallMode legacyNativeTools(const rapidjson::Value& obj,
                                      nexus::ToolCallMode current) {
  if (!obj.IsObject() || !obj.HasMember("send_native_tools")) return current;
  return nexus::getBool(obj, "send_native_tools")
             ? nexus::ToolCallMode::native
             : nexus::ToolCallMode::schema;
}

bool readJsonFile(const std::string& path, rapidjson::Document& out,
                  std::string& err) {
  std::ifstream f(path);
  if (!f.is_open()) {
    err = "cannot open " + path;
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
  // THE TYPED-PARSE GATE: every consumer below reads members, so a scalar or
  // array root is a load failure, not a value that reaches member access.
  if (!nexus::parseJsonObject(text, out, &err)) return false;
  return true;
}

// Field names mirror clients.json provider entries verbatim so existing
// blocks paste straight over. Unset per-provider fields inherit from the
// top-level inference block (the qt-irc-test collectProviders contract): a
// provider that only carries name+api_key still lands with a working
// apiUrl/model/knobs instead of being dropped by the rotator for an empty
// apiUrl.
void applyProviderBlock(const rapidjson::Value& p, nexus::Provider& prov,
                        const nexus::LlamaConfig& tld) {
  const std::string urlDefault = tld.apiUrl.empty() ? prov.apiUrl : tld.apiUrl;
  const std::string modelDefault = tld.model.empty() ? prov.model : tld.model;
  prov.name = nexus::getString(p, "name", prov.name);
  prov.role = nexus::getString(p, "role", prov.role);
  prov.apiUrl = nexus::getString(p, "api_url",
                                 nexus::getString(p, "url", urlDefault));
  prov.apiKey =
      nexus::getString(p, "api_key", nexus::getString(p, "key", prov.apiKey));
  prov.model = nexus::getString(p, "model", modelDefault);
  // THE PER-ROLE MODEL DEFAULT (`inference.role_models`, the
  // config-interface pass Task 2): a RESERVED provider that declares NO
  // explicit `model` takes its role's default — the role's model outranks
  // the general `inference.model` for a reserved provider (the distill
  // pool's small fast model is declarable here, no hand-editing every
  // block). An explicit `providers[].model` already won above (the line
  // before); a GENERAL-pool provider is NEVER touched by role_models (its
  // model is the chat surface's business — the clobber class, in reverse).
  if (!p.HasMember("model") && !nexus::isGeneralPoolRole(prov.role)) {
    const auto roleIt = tld.roleModels.find(prov.role);
    if (roleIt != tld.roleModels.end()) prov.model = roleIt->second;
  }
  // The USER-AGENT: inherits the rotation-wide `user_agent` knob; a
  // per-provider key overrides it (empty = the built-in default).
  prov.userAgent = nexus::getString(p, "user_agent", tld.userAgent);
  // models.dev linkage: explicit id wins; empty falls back to the provider's
  // `name` at resolution time (never to the API URL).
  prov.catalogProvider =
      nexus::getString(p, "catalog_provider", tld.catalogProvider);
  prov.temperature = nexus::getDouble(p, "temperature", tld.temperature);
  prov.topP = nexus::getDouble(p, "top_p", tld.topP);
  prov.topK = nexus::getInt(p, "top_k", tld.topK);
  prov.maxTokens = nexus::getInt(p, "max_tokens", tld.maxTokens);
  prov.presencePenalty =
      nexus::getDouble(p, "presence_penalty", tld.presencePenalty);
  prov.frequencyPenalty =
      nexus::getDouble(p, "frequency_penalty", tld.frequencyPenalty);
  prov.repetitionPenalty =
      nexus::getDouble(p, "repetition_penalty", tld.repetitionPenalty);
  // default -1 = server picks
  if (p.IsObject() && p.HasMember("seed")) prov.seed = nexus::getInt(p, "seed");
  if (p.IsObject() && p.HasMember("max_tokens_param"))
    prov.maxTokensParam = nexus::getString(p, "max_tokens_param");
  // THE PER-PROVIDER CONTEXT WINDOW (2026-11-15): the provider block names
  // the model AND the endpoint that serves it, so the window belongs HERE
  // (data the operator controls) — not in a constant in the code, and not
  // inherited from a catalog entry that may be stale for this endpoint (the
  // operator's live model: the catalog's nvidia entry says 262144, the
  // model is a 1M-window model everywhere else). 0 = unset (inherit).
  if (p.IsObject() && p.HasMember("max_context_tokens"))
    prov.maxContextTokens = nexus::getInt64(p, "max_context_tokens");
  if (p.IsObject() && p.HasMember("disable_thinking"))
    prov.disableThinking = nexus::getBool(p, "disable_thinking");
  if (p.IsObject() && p.HasMember("enable_thinking"))
    prov.enableThinking = nexus::getBool(p, "enable_thinking");
  // GLM clear_thinking inherits the top-level inference block (the user's
  // rotation-wide default), per-provider overrides. Its send_* gate follows
  // the same inheritance contract.
  prov.clearThinking = nexus::getBool(p, "clear_thinking", tld.clearThinking);
  prov.sendClearThinking =
      nexus::getBool(p, "send_clear_thinking", tld.sendClearThinking);
  // Reasoning knobs inherit the top-level inference block (rotation-wide
  // default); a per-provider key overrides.
  prov.reasoningEffort =
      nexus::getString(p, "reasoning_effort", tld.reasoningEffort);
  prov.reasoningBudgetTokens =
      nexus::getInt64(p, "reasoning_budget_tokens", tld.reasoningBudgetTokens);
  prov.reasoningBudgetParam =
      nexus::getString(p, "reasoning_budget_param", tld.reasoningBudgetParam);
  prov.sendReasoningBudget =
      nexus::getBool(p, "send_reasoning_budget", tld.sendReasoningBudget);
  // send_stream INHERITS the top-level `stream` knob (the operator's
  // rotation-wide intent): stream:true ⇒ every provider streams unless it
  // explicitly opts out; stream:false/unset ⇒ nobody streams. An explicit
  // per-provider send_stream always overrides — a non-SSE backend can sit
  // in an otherwise-streaming rotation (and vice versa).
  prov.sendStream = nexus::getBool(p, "send_stream", tld.sendStream);
  // Silent-stream stall budget inherits the top-level inference default;
  // a per-provider key overrides (NIM TTFB is minutes, fast shims 60s).
  prov.stallTimeoutS =
      nexus::getInt(p, "stall_timeout_s", tld.stallTimeoutS);
  if (prov.stallTimeoutS < 1) prov.stallTimeoutS = 1;
  // Tool-call carrier: inherit the rotation-wide mode, then the legacy key,
  // then the explicit per-provider tool_call_mode. send_tools gates the
  // catalog in BOTH modes (default true).
  prov.toolCallMode = legacyNativeTools(p, tld.toolCallMode);
  prov.toolCallMode = readToolCallMode(p, prov.toolCallMode);
  prov.sendTools = nexus::getBool(p, "send_tools", tld.sendTools);
  if (p.IsObject() && p.HasMember("sse_adapter"))
    prov.sseAdapter = nexus::getString(p, "sse_adapter");
  if (p.IsObject() && p.HasMember("insecure_skip_tls_verify")) {
    prov.insecureSkipTlsVerify = nexus::getBool(p, "insecure_skip_tls_verify");
    if (prov.insecureSkipTlsVerify)
      Logger::log("provider '" + prov.name + "' has insecure_skip_tls_verify "
                  "— TLS verification DISABLED for this endpoint (docs say "
                  "dev-only; anything sent to it can be intercepted)",
                  Logger::WARN, "config");
  }
  if (p.IsObject() && p.HasMember("send_top_k"))
    prov.sendTopK = nexus::getBool(p, "send_top_k");
  if (p.IsObject() && p.HasMember("send_repetition_penalty"))
    prov.sendRepetitionPenalty = nexus::getBool(p, "send_repetition_penalty");
  if (p.IsObject() && p.HasMember("send_presence_penalty"))
    prov.sendPresencePenalty = nexus::getBool(p, "send_presence_penalty");
  if (p.IsObject() && p.HasMember("send_frequency_penalty"))
    prov.sendFrequencyPenalty = nexus::getBool(p, "send_frequency_penalty");
  if (p.IsObject() && p.HasMember("send_seed"))
    prov.sendSeed = nexus::getBool(p, "send_seed");
  if (p.IsObject() && p.HasMember("send_response_format"))
    prov.sendResponseFormat = nexus::getBool(p, "send_response_format");
  // (reasoning carriage is UNIVERSAL — no per-provider knob; see provider.h.)
  // THE L3 HONESTY WARN (the audit's finding, config-interface pass Task
  // 2): a provider block that resolves to NO api_url (no block url AND no
  // top-level default) used to vanish SILENTLY from the rotation (the
  // rotator drops empty-url providers). Now it is loud: the load succeeds
  // (the warn is the honesty fix, not a new failure) but the operator sees
  // exactly which provider will not ride.
  if (prov.apiUrl.empty()) {
    Logger::log("config: provider '" + prov.name +
                    "' has no api_url (no block url and no top-level "
                    "default) — it will be DROPPED from the rotation",
                Logger::WARN, "config");
  }
}

// Apply the `inference` object onto cfg. Called for base file and overlay;
// later writes win, per-field. Top-level knobs are read FIRST so provider
// entries below inherit them (collectProviders semantics).
void applyInference(const rapidjson::Value& inf, nexus::LlamaConfig& cfg) {
  if (!inf.IsObject()) return;
  cfg.apiUrl = nexus::getString(inf, "api_url",
                                nexus::getString(inf, "url", cfg.apiUrl));
  cfg.apiKey = nexus::getString(inf, "api_key", cfg.apiKey);
  cfg.model = nexus::getString(inf, "model", cfg.model);
  // THE PER-ROLE MODEL DEFAULTS (`inference.role_models`, the
  // config-interface pass Task 2): an object mapping a role tag to the
  // model its RESERVED providers run. Applied at applyProviderBlock (a
  // reserved provider with no explicit model takes its role's model; an
  // explicit providers[].model still wins; the general pool is untouched).
  if (inf.HasMember("role_models") && inf["role_models"].IsObject()) {
    cfg.roleModels.clear();
    for (const auto& m : inf["role_models"].GetObject()) {
      if (!m.value.IsString()) continue;
      cfg.roleModels[std::string(m.name.GetString(),
                                 m.name.GetStringLength())] =
          std::string(m.value.GetString(), m.value.GetStringLength());
    }
  }
  // The USER-AGENT knob (rotation-wide default): the chat client must
  // identify itself instead of riding libcurl's anonymous "curl/<version>".
  cfg.userAgent = nexus::getString(inf, "user_agent", cfg.userAgent);
  cfg.catalogProvider =
      nexus::getString(inf, "catalog_provider", cfg.catalogProvider);
  if (inf.HasMember("temperature"))
    cfg.temperature = nexus::getDouble(inf, "temperature", cfg.temperature);
  if (inf.HasMember("top_p"))
    cfg.topP = nexus::getDouble(inf, "top_p", cfg.topP);
  if (inf.HasMember("top_k")) cfg.topK = nexus::getInt(inf, "top_k", cfg.topK);
  if (inf.HasMember("max_tokens"))
    cfg.maxTokens = nexus::getInt(inf, "max_tokens", cfg.maxTokens);
  // THE TOOL-LOOP CAP (2026-12-12): the tool ROUNDS one turn may run before
  // the engine takes the final (tool-free) step. 0 = unbounded (opencode's
  // "unset" shape). Rotation-wide: the bound is the ENGINE's, not a
  // provider's.
  if (inf.HasMember("max_tool_iterations")) {
    cfg.maxToolIterations =
        nexus::getInt(inf, "max_tool_iterations", cfg.maxToolIterations);
    // THE OPERATOR-VISIBILITY PROMISE (the design): a non-default cap is an
    // ENGINE-wide policy change — say so once at load time (the engine's
    // [max-steps] WARN only fires when the cap actually trips).
    if (cfg.maxToolIterations != nexus::LlamaConfig{}.maxToolIterations)
      Logger::log(
          "config: inference.max_tool_iterations=" +
              std::to_string(cfg.maxToolIterations) +
              (cfg.maxToolIterations > 0
                   ? " (tool rounds per turn, then one tool-free final step)"
                   : " (unbounded tool rounds)"),
          Logger::INFO, "config");
  }
  if (inf.HasMember("presence_penalty"))
    cfg.presencePenalty =
        nexus::getDouble(inf, "presence_penalty", cfg.presencePenalty);
  if (inf.HasMember("frequency_penalty"))
    cfg.frequencyPenalty =
        nexus::getDouble(inf, "frequency_penalty", cfg.frequencyPenalty);
  if (inf.HasMember("repetition_penalty"))
    cfg.repetitionPenalty =
        nexus::getDouble(inf, "repetition_penalty", cfg.repetitionPenalty);
  if (inf.HasMember("max_context_tokens")) {
    cfg.maxContextTokens = nexus::getInt64(inf, "max_context_tokens");
    cfg.maxContextTokensSet = true;  // explicit override (not a silent default)
  }
  // REMOVED knob: "context_window" (message count). The window is the
  // MODEL's context length — resolved from the model catalog, override via
  // max_context_tokens. A stale "context_window" in config warns loudly.
  if (inf.HasMember("context_window"))
    Logger::log("config: 'inference.context_window' was removed — the "
                "context window is the model's context length "
                "(model catalog / max_context_tokens); key ignored",
                Logger::WARN, "config");
  // THE COMPACTION BUFFER (2026-11-11): the tokens kept FREE below the
  // model's limit — the compaction fires at (window - buffer). 0 (the
  // default) means "unset": 15% of the window, or 16000 tokens when the
  // window is at least twice that (opencode's shape). The old
  // `reserved_context_tokens` knob subtracted the pending reply's room
  // from the window as well, which fired the compaction at 68.75% of a
  // 262144 window — no agent does that.
  if (inf.HasMember("reserved_context_tokens"))
    Logger::log("config: 'inference.reserved_context_tokens' was replaced "
                "by 'inference.compaction_buffer_tokens' (the tokens kept "
                "free below the model's limit); key ignored",
                Logger::WARN, "config");
  if (inf.HasMember("compaction_buffer_tokens"))
    cfg.reservedContextTokens = nexus::getInt64(inf, "compaction_buffer_tokens");
  // The memory CAPTURE (the 2026-11-16 memory system redesign, phase 4 ✓):
  // the distiller thread ✓ — ON by default ✓ (the spec ✓). The operator
  // turns it off when the extra LLM call is not wanted ✓.
  if (inf.HasMember("memory_capture"))
    cfg.memoryCapture = nexus::getBool(inf, "memory_capture");
  // THE CAPTURE'S KNOBS ✓ (G5 Task 7): the trigger ✓ + the condense
  // lifecycle ✓ (the kill switch + the accumulation knob ✓).
  if (inf.HasMember("memory_capture_min_tokens"))
    cfg.memoryCaptureMinTokens =
        nexus::getInt64(inf, "memory_capture_min_tokens");
  if (inf.HasMember("memory_capture_min_tool_calls"))
    cfg.memoryCaptureMinToolCalls =
        (int)nexus::getInt64(inf, "memory_capture_min_tool_calls");
  if (inf.HasMember("memory_condense"))
    cfg.memoryCondense = nexus::getBool(inf, "memory_condense");
  if (inf.HasMember("memory_condense_min_new_records"))
    cfg.memoryCondenseMinNewRecords =
        (int)nexus::getInt64(inf, "memory_condense_min_new_records");
  // THE ROLE-FALLBACK ESCAPE HATCH ✓ (G6): the reservation is deliberate
  // by default ✓ — the knob is the operator's opt-in ✓.
  if (inf.HasMember("memory_capture_role_fallback"))
    cfg.memoryCaptureRoleFallback =
        nexus::getBool(inf, "memory_capture_role_fallback");
  // Requests ship stream:true ONLY when streaming is explicitly enabled.
  if (inf.HasMember("stream")) cfg.stream = nexus::getBool(inf, "stream");
  // Carrier for provider-block inheritance (see applyProviderBlock): the
  // top-level `stream` is the rotation-wide DEFAULT for send_stream, so
  // mirror it BEFORE the providers loop runs.
  cfg.sendStream = cfg.stream;
  // Reasoning knobs: settable ONCE at the top level for the whole rotation
  // (per-provider blocks override). LlamaConfig carries them so
  // applyProviderBlock can inherit the same way temperature etc. do —
  // a per-provider copy is what actually ships in requests.
  if (inf.HasMember("reasoning_effort"))
    cfg.reasoningEffort = nexus::getString(inf, "reasoning_effort");
  // GLM clear_thinking: rotation-wide default, inherited by every provider
  // block (applyProviderBlock), overridable per-provider.
  if (inf.HasMember("clear_thinking"))
    cfg.clearThinking = nexus::getBool(inf, "clear_thinking");
  if (inf.HasMember("send_clear_thinking"))
    cfg.sendClearThinking = nexus::getBool(inf, "send_clear_thinking");
  // Silent-stream stall budget: rotation-wide default for both zombie
  // guards (LOW_SPEED + appdata clock). Reasoning endpoints with minute-scale
  // TTFB raise this once here instead of per provider.
  if (inf.HasMember("stall_timeout_s"))
    cfg.stallTimeoutS = nexus::getInt(inf, "stall_timeout_s");
  // Tool-call carrier: rotation-wide default (industry standard = native;
  // per-provider overrides). Both modes ship the tools catalog and produce
  // the same native assistant message; schema adds response_format.
  cfg.toolCallMode = legacyNativeTools(inf, cfg.toolCallMode);
  cfg.toolCallMode = readToolCallMode(inf, cfg.toolCallMode);
  if (inf.HasMember("send_tools"))
    cfg.sendTools = nexus::getBool(inf, "send_tools");
  if (inf.HasMember("reasoning_budget_tokens"))
    cfg.reasoningBudgetTokens = nexus::getInt64(inf, "reasoning_budget_tokens");
  if (inf.HasMember("reasoning_budget_param"))
    cfg.reasoningBudgetParam = nexus::getString(inf, "reasoning_budget_param");
  if (inf.HasMember("send_reasoning_budget"))
    cfg.sendReasoningBudget = nexus::getBool(inf, "send_reasoning_budget");
  if (inf.HasMember("providers") && inf["providers"].IsArray()) {
    cfg.providers.clear();
    for (const auto& p : inf["providers"].GetArray()) {
      nexus::Provider prov;  // defaults; per-provider overrides win
      applyProviderBlock(p, prov, cfg);
      cfg.providers.push_back(prov);
    }
    // The flat CHAT model backfills from the GENERAL pool's head — a
    // role-reserved provider first in config must NOT seed the chat model
    // (the 2026-12-22 D-class at the load-time backfill; the degenerate
    // all-reserved fallback lives in chatPoolHead — no worse than the old
    // providers.front() pick). LlamaClient::init mirrors this.
    if (cfg.model.empty()) {
      if (const nexus::Provider* head = nexus::chatPoolHead(cfg.providers);
          head != nullptr && !head->model.empty()) {
        cfg.model = head->model;
      }
    }
  }
}

// Substitute ${NEXUS_*} placeholders in a system prompt template. Mirrors
// kimi-code's system.md rendering (Jinja `${name}` placeholders) but with a
// tiny fixed substitution set — no template engine dependency. Unknown
// placeholders are left verbatim so a typo doesn't silently blank a section.
std::string substituteOne(const std::string& s, const std::string& key, const std::string& value) {
  std::string out;
  out.reserve(s.size());
  const std::string token = "${" + key + "}";
  std::size_t pos = 0;
  while (true) {
    std::size_t found = s.find(token, pos);
    if (found == std::string::npos) {
      out.append(s, pos, std::string::npos);
      break;
    }
    out.append(s, pos, found - pos);
    out += value;
    pos = found + token.size();
  }
  return out;
}

std::string renderSystemPrompt(const std::string& path) {
  std::ifstream f(path);
  if (!f.is_open()) {
    Logger::log("system prompt file not found: " + path, Logger::ERROR, "config");
    return "";
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  std::string tpl = ss.str();

  // Working directory — project root (std::filesystem gives an absolute path).
  std::string workDir;
  std::error_code ec;
  workDir = std::filesystem::current_path(ec).string();
  if (ec) workDir = ".";

  // OS / shell — best-effort; degrade gracefully when the env is unset.
  std::string os;
#ifdef __linux__
  os = "Linux";
#elif defined(_WIN32)
  os = "Windows";
#elif defined(__APPLE__)
  os = "macOS";
#else
  os = "Unknown";
#endif
  const char* shellEnv = std::getenv("SHELL");
  const std::string shell = shellEnv && *shellEnv ? shellEnv : "/bin/sh";

  // ISO timestamp.
  std::time_t now = std::time(nullptr);
  char buf[64];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", std::localtime(&now));
  const std::string iso = buf;

  // AGENTS.md — merged roots. nexus-agent reads AGENTS.md (and .claude/
  // variants) if present; empty string when absent (the prompt section keeps
  // its fallback prose).
  std::string agentsMd;
  for (const char* cand : {"AGENTS.md", "CLAUDE.md", ".claude/CLAUDE.md"}) {
    std::ifstream af(cand);
    if (af.is_open()) {
      std::ostringstream as;
      as << af.rdbuf();
      agentsMd += as.str();
      if (!agentsMd.empty() && agentsMd.back() != '\n') agentsMd += '\n';
    }
  }

  tpl = substituteOne(tpl, "NEXUS_OS", os);
  tpl = substituteOne(tpl, "NEXUS_SHELL", shell);
  tpl = substituteOne(tpl, "NEXUS_NOW", iso);
  tpl = substituteOne(tpl, "NEXUS_WORK_DIR", workDir);
  tpl = substituteOne(tpl, "NEXUS_AGENTS_MD", agentsMd);
  return tpl;
}

}  // namespace

#ifdef HAVE_VALIJSON
// Validate the config against schemas/config.schema.json. A missing schema
// file degrades to structural-only validation (parse already ran); a schema
// that EXISTS but rejects the config is fatal — bad knobs must not reach
// LlamaClient. `err` (when given) names the FIRST violation (the JSON
// pointer + the description) so the /config save gate can surface the
// offending knob to the operator (the load path passes nullptr — it logs).
bool validateAgainstSchema(const rapidjson::Value& merged, std::string* err) {
  if (err) err->clear();
  std::ifstream sf("schemas/config.schema.json");
  if (!sf.is_open()) {
    Logger::log("config schema file not found; skipping valijson check", Logger::WARN, "config");
    return true;
  }
  const std::string schemaText((std::istreambuf_iterator<char>(sf)),
                               std::istreambuf_iterator<char>());
  rapidjson::Document schemaJson;
  std::string errs;
  if (!nexus::parseJson(schemaText, schemaJson, &errs)) {
    Logger::log("config schema parse error: " + errs, Logger::ERROR, "config");
    return false;
  }
  try {
    valijson::Schema schema;
    valijson::SchemaParser parser;
    valijson::adapters::RapidJsonAdapter schemaAdapter(schemaJson);
    parser.populateSchema(schemaAdapter, schema);

    valijson::Validator validator;
    valijson::ValidationResults results;
    valijson::adapters::RapidJsonAdapter configAdapter(merged);
    if (!validator.validate(schema, configAdapter, &results)) {
      for (const auto& e : results) {
        std::string pointer;
        for (const auto& c : e.context) {
          pointer += "/" + c;
        }
        const std::string violation =
            "config schema violation at '" + pointer + "': " + e.description;
        Logger::log(violation, Logger::ERROR, "config");
        if (err && err->empty()) *err = violation;
      }
      return false;
    }
  } catch (const std::exception& e) {
    Logger::log(std::string("valijson threw while validating config: ") + e.what(), Logger::ERROR, "config");
    return false;
  }
  return true;
}
#else
bool validateAgainstSchema(const rapidjson::Value&, std::string* err) {
  if (err) err->clear();
  return true;
}
#endif

bool loadConfig(const std::string& path, const std::string& overlayPath, Config& out) {
  rapidjson::Document base;
  rapidjson::Document overlay;
  std::string err;
  if (!readJsonFile(path, base, err)) {
    Logger::log("config load failed: " + err, Logger::ERROR, "config");
    return false;
  }
  bool haveOverlay = false;
  if (!overlayPath.empty()) {
    std::ifstream probe(overlayPath);
    if (probe.good()) {
      probe.close();
      if (!readJsonFile(overlayPath, overlay, err)) {
        Logger::log("overlay load failed: " + err, Logger::ERROR, "config");
        return false;
      }
      haveOverlay = true;
    }
  }

  // Merge shallowly: overlay wins field-by-field; providers replace.
  // (Documents own their trees — every merged value is a deep copy.)
  rapidjson::Document merged;
  merged.CopyFrom(base, merged.GetAllocator());
  if (haveOverlay) {
    for (auto it = overlay.MemberBegin(); it != overlay.MemberEnd(); ++it) {
      const std::string key(it->name.GetString(), it->name.GetStringLength());
      auto mit = merged.FindMember(key.c_str());
      if (mit != merged.MemberEnd()) {
        mit->value.CopyFrom(it->value, merged.GetAllocator());
      } else {
        rapidjson::Value keyV(key.c_str(),
                              static_cast<rapidjson::SizeType>(key.size()),
                              merged.GetAllocator());
        rapidjson::Value val;
        val.CopyFrom(it->value, merged.GetAllocator());
        merged.AddMember(keyV, val, merged.GetAllocator());
      }
    }
  }

  // THE OVERLAY-SHADOW WARN (the config-interface pass Task 2): the merge
  // is SHALLOW per top-level member — an overlay carrying an `inference`
  // block REPLACES the entire subtree. If the overlay's inference block
  // LACKS a key the baseline carried that the UI owns (model / role_models),
  // a UI write to that key would silently no-op (the overlay hides it). The
  // overlay still wins (it is the operator's); the shadow is WARNED, never
  // silent.
  if (haveOverlay && overlay.IsObject() && overlay.HasMember("inference") &&
      overlay["inference"].IsObject() && base.IsObject() &&
      base.HasMember("inference") && base["inference"].IsObject()) {
    const rapidjson::Value& ovInf = overlay["inference"];
    const rapidjson::Value& bsInf = base["inference"];
    std::string shadowed;
    for (const char* owned : {"model", "role_models"}) {
      if (bsInf.HasMember(owned) && !ovInf.HasMember(owned)) {
        if (!shadowed.empty()) shadowed += ", ";
        shadowed += owned;
      }
    }
    if (!shadowed.empty()) {
      Logger::log("config: the overlay shadows the UI-owned inference key(s) " +
                      shadowed +
                      " — the overlay wins, but UI writes to those keys will "
                      "not take effect (the merge replaces the whole inference "
                      "subtree)",
                  Logger::WARN, "config");
    }
  }

  if (!validateAgainstSchema(merged)) return false;

  // System prompt comes from a .md template file (kimi-code style), not an
  // inline config string. Absent/missing path degrades to an empty prompt —
  // no fallback persona lives in code.
  out.systemPrompt =
      renderSystemPrompt(nexus::getString(merged, "system_prompt_path"));
  out.dbPath = nexus::getString(merged, "db_path", out.dbPath);
  // Tool-plugin paths (optional; defaults in config.h).
  if (merged.HasMember("tools_config_path"))
    out.toolsConfigPath = nexus::getString(merged, "tools_config_path");
  if (merged.HasMember("tools_lib_dir"))
    out.toolsLibDir = nexus::getString(merged, "tools_lib_dir");
  out.theme = nexus::getString(merged, "theme", out.theme);
  // MCP serve surface: non-empty array REPLACES the curated defaults;
  // absent or empty leaves the curated list (empty vector = defaults).
  if (merged.HasMember("mcp") && merged["mcp"].IsObject() &&
      merged["mcp"].HasMember("expose") &&
      merged["mcp"]["expose"].IsArray()) {
    out.mcpExpose.clear();
    for (const auto& name : merged["mcp"]["expose"].GetArray()) {
      if (name.IsString())
        out.mcpExpose.emplace_back(name.GetString(), name.GetStringLength());
    }
  }
  // MCP inbound servers (Stage 2): keyed objects; `command` required
  // (schema-enforced), the rest defaulted in the struct.
  if (merged.HasMember("mcp_servers") && merged["mcp_servers"].IsObject()) {
    for (auto sit = merged["mcp_servers"].MemberBegin();
         sit != merged["mcp_servers"].MemberEnd(); ++sit) {
      const std::string key(sit->name.GetString(), sit->name.GetStringLength());
      const rapidjson::Value& sc = sit->value;
      if (!sc.IsObject()) continue;
      McpServerConfig cfg;
      cfg.command = nexus::getString(sc, "command");
      if (sc.HasMember("args") && sc["args"].IsArray())
        for (const auto& a : sc["args"].GetArray())
          if (a.IsString())
            cfg.args.emplace_back(a.GetString(), a.GetStringLength());
      if (sc.HasMember("env") && sc["env"].IsObject())
        for (auto eit = sc["env"].MemberBegin(); eit != sc["env"].MemberEnd();
             ++eit)
          if (eit->value.IsString())
            cfg.env[std::string(eit->name.GetString(),
                                eit->name.GetStringLength())] =
                std::string(eit->value.GetString(),
                            eit->value.GetStringLength());
      cfg.enabled = nexus::getBool(sc, "enabled", true);
      if (sc.HasMember("allow") && sc["allow"].IsArray())
        for (const auto& a : sc["allow"].GetArray())
          if (a.IsString())
            cfg.allow.emplace_back(a.GetString(), a.GetStringLength());
      if (sc.HasMember("timeout_ms") && sc["timeout_ms"].IsInt())
        cfg.timeoutMs = sc["timeout_ms"].GetInt();
      out.mcpServers[key] = std::move(cfg);
    }
  }
  if (merged.HasMember("permissions") && merged["permissions"].IsObject()) {
    const rapidjson::Value& perm = merged["permissions"];
    if (perm.HasMember("mode") && perm["mode"].IsString())
      out.permissionMode = nexus::getString(perm, "mode");
    if (perm.HasMember("gated_tools") && perm["gated_tools"].IsArray()) {
      out.permissionGatedTools.clear();
      for (const auto& t : perm["gated_tools"].GetArray())
        if (t.IsString())
          out.permissionGatedTools.emplace_back(t.GetString(),
                                               t.GetStringLength());
    }
  }
  if (merged.HasMember("subagent") && merged["subagent"].IsObject()) {
    const rapidjson::Value& sa = merged["subagent"];
    if (sa.HasMember("max_parallel") && sa["max_parallel"].IsInt())
      out.subagent.maxParallel = sa["max_parallel"].GetInt();
    if (sa.HasMember("max_depth") && sa["max_depth"].IsInt())
      out.subagent.maxDepth = sa["max_depth"].GetInt();
  }
  if (merged.HasMember("inference")) {
    applyInference(merged["inference"], out.llama);
  } else {
    static const rapidjson::Value kNoInference(rapidjson::kNullType);
    applyInference(kNoInference, out.llama);
  }
  return true;
}

std::string expandEnvRefs(const std::string& in) {
  std::string out;
  std::size_t i = 0;
  while (i < in.size()) {
    if (in[i] == '$' && i + 1 < in.size() && in[i + 1] == '{') {
      const std::size_t close = in.find('}', i + 2);
      if (close == std::string::npos) {
        out.append(in, i, std::string::npos);
        break;
      }
      const std::string name = in.substr(i + 2, close - (i + 2));
      const char* v = std::getenv(name.c_str());
      if (v) out += v;  // unset -> empty (documented semantics)
      i = close + 1;
    } else {
      out += in[i++];
    }
  }
  return out;
}

}  // namespace agent

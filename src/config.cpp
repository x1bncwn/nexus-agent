#include "config.h"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <json/json.h>

#include "core/logger.hpp"

#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/jsoncpp_adapter.hpp>
#include <valijson/validation_results.hpp>
#include <valijson/validator.hpp>
#endif

namespace agent {

namespace {

bool readJsonFile(const std::string& path, Json::Value& out, std::string& err) {
  std::ifstream f(path);
  if (!f.is_open()) {
    err = "cannot open " + path;
    return false;
  }
  Json::CharReaderBuilder rb;
  return Json::parseFromStream(rb, f, &out, &err);
}

// Field names mirror clients.json provider entries verbatim so existing
// blocks paste straight over. Unset per-provider fields inherit from the
// top-level inference block (the qt-irc-test collectProviders contract): a
// provider that only carries name+api_key still lands with a working
// apiUrl/model/knobs instead of being dropped by the rotator for an empty
// apiUrl.
void applyProviderBlock(const Json::Value& p, nexus::Provider& prov,
                        const nexus::LlamaConfig& tld) {
  prov.name = p.get("name", prov.name).asString();
  prov.role = p.get("role", prov.role).asString();
  prov.apiUrl = p.get("api_url", p.get("url", tld.apiUrl.empty() ? prov.apiUrl
                                                                 : tld.apiUrl))
                    .asString();
  prov.apiKey = p.get("api_key", p.get("key", prov.apiKey)).asString();
  prov.model = p.get("model", tld.model.empty() ? prov.model : tld.model)
                   .asString();
  // models.dev linkage: explicit id wins; empty falls back to the provider's
  // `name` at resolution time (never to the API URL).
  prov.catalogProvider =
      p.get("catalog_provider", tld.catalogProvider).asString();
  if (p.isMember("temperature")) prov.temperature = p["temperature"].asDouble();
  else prov.temperature = tld.temperature;
  if (p.isMember("top_p")) prov.topP = p["top_p"].asDouble();
  else prov.topP = tld.topP;
  if (p.isMember("top_k")) prov.topK = p["top_k"].asInt();
  else prov.topK = tld.topK;
  if (p.isMember("max_tokens")) prov.maxTokens = p["max_tokens"].asInt();
  else prov.maxTokens = tld.maxTokens;
  if (p.isMember("presence_penalty")) prov.presencePenalty = p["presence_penalty"].asDouble();
  else prov.presencePenalty = tld.presencePenalty;
  if (p.isMember("frequency_penalty")) prov.frequencyPenalty = p["frequency_penalty"].asDouble();
  else prov.frequencyPenalty = tld.frequencyPenalty;
  if (p.isMember("repetition_penalty")) prov.repetitionPenalty = p["repetition_penalty"].asDouble();
  else prov.repetitionPenalty = tld.repetitionPenalty;
  if (p.isMember("seed")) prov.seed = p["seed"].asInt();  // default -1 = server picks
  if (p.isMember("max_tokens_param")) prov.maxTokensParam = p["max_tokens_param"].asString();
  // THE PER-PROVIDER CONTEXT WINDOW (2026-11-15): the provider block names
  // the model AND the endpoint that serves it, so the window belongs HERE
  // (data the operator controls) — not in a constant in the code, and not
  // inherited from a catalog entry that may be stale for this endpoint (the
  // operator's live model: the catalog's nvidia entry says 262144, the
  // model is a 1M-window model everywhere else). 0 = unset (inherit).
  if (p.isMember("max_context_tokens"))
    prov.maxContextTokens = p["max_context_tokens"].asInt64();
  if (p.isMember("disable_thinking")) prov.disableThinking = p["disable_thinking"].asBool();
  if (p.isMember("enable_thinking")) prov.enableThinking = p["enable_thinking"].asBool();
  // GLM clear_thinking inherits the top-level inference block (the user's
  // rotation-wide default), per-provider overrides. Its send_* gate follows
  // the same inheritance contract.
  prov.clearThinking = p.get("clear_thinking", tld.clearThinking).asBool();
  prov.sendClearThinking = p.get("send_clear_thinking",
                                  tld.sendClearThinking).asBool();
  // Reasoning knobs inherit the top-level inference block (rotation-wide
  // default); a per-provider key overrides.
  prov.reasoningEffort = p.get("reasoning_effort", tld.reasoningEffort).asString();
  if (p.isMember("reasoning_budget_tokens"))
    prov.reasoningBudgetTokens = p["reasoning_budget_tokens"].asInt64();
  else
    prov.reasoningBudgetTokens = tld.reasoningBudgetTokens;
  prov.reasoningBudgetParam =
      p.get("reasoning_budget_param", tld.reasoningBudgetParam).asString();
  if (p.isMember("send_reasoning_budget"))
    prov.sendReasoningBudget = p["send_reasoning_budget"].asBool();
  else
    prov.sendReasoningBudget = tld.sendReasoningBudget;
  // send_stream INHERITS the top-level `stream` knob (the operator's
  // rotation-wide intent): stream:true ⇒ every provider streams unless it
  // explicitly opts out; stream:false/unset ⇒ nobody streams. An explicit
  // per-provider send_stream always overrides — a non-SSE backend can sit
  // in an otherwise-streaming rotation (and vice versa).
  prov.sendStream = p.get("send_stream", tld.sendStream).asBool();
  // Silent-stream stall budget inherits the top-level inference default;
  // a per-provider key overrides (NIM TTFB is minutes, fast shims 60s).
  prov.stallTimeoutS = p.get("stall_timeout_s", tld.stallTimeoutS).asInt();
  if (prov.stallTimeoutS < 1) prov.stallTimeoutS = 1;
  if (p.isMember("send_native_tools")) prov.sendNativeTools = p["send_native_tools"].asBool();
  else prov.sendNativeTools = tld.sendNativeTools;  // rotation-wide default
  if (p.isMember("sse_adapter")) prov.sseAdapter = p["sse_adapter"].asString();
  if (p.isMember("insecure_skip_tls_verify")) {
    prov.insecureSkipTlsVerify = p["insecure_skip_tls_verify"].asBool();
    if (prov.insecureSkipTlsVerify)
      Logger::log("provider '" + prov.name + "' has insecure_skip_tls_verify "
                  "— TLS verification DISABLED for this endpoint (docs say "
                  "dev-only; anything sent to it can be intercepted)",
                  Logger::WARN, "config");
  }
  if (p.isMember("send_top_k")) prov.sendTopK = p["send_top_k"].asBool();
  if (p.isMember("send_repetition_penalty")) prov.sendRepetitionPenalty = p["send_repetition_penalty"].asBool();
  if (p.isMember("send_presence_penalty")) prov.sendPresencePenalty = p["send_presence_penalty"].asBool();
  if (p.isMember("send_frequency_penalty")) prov.sendFrequencyPenalty = p["send_frequency_penalty"].asBool();
  if (p.isMember("send_seed")) prov.sendSeed = p["send_seed"].asBool();
  if (p.isMember("send_response_format")) prov.sendResponseFormat = p["send_response_format"].asBool();
}

// Apply the `inference` object onto cfg. Called for base file and overlay;
// later writes win, per-field. Top-level knobs are read FIRST so provider
// entries below inherit them (collectProviders semantics).
void applyInference(const Json::Value& inf, nexus::LlamaConfig& cfg) {
  if (!inf.isObject()) return;
  cfg.apiUrl = inf.get("api_url", inf.get("url", cfg.apiUrl)).asString();
  cfg.apiKey = inf.get("api_key", cfg.apiKey).asString();
  cfg.model = inf.get("model", cfg.model).asString();
  cfg.catalogProvider =
      inf.get("catalog_provider", cfg.catalogProvider).asString();
  if (inf.isMember("temperature")) cfg.temperature = inf["temperature"].asDouble();
  if (inf.isMember("top_p")) cfg.topP = inf["top_p"].asDouble();
  if (inf.isMember("top_k")) cfg.topK = inf["top_k"].asInt();
  if (inf.isMember("max_tokens")) cfg.maxTokens = inf["max_tokens"].asInt();
  if (inf.isMember("presence_penalty")) cfg.presencePenalty = inf["presence_penalty"].asDouble();
  if (inf.isMember("frequency_penalty")) cfg.frequencyPenalty = inf["frequency_penalty"].asDouble();
  if (inf.isMember("repetition_penalty")) cfg.repetitionPenalty = inf["repetition_penalty"].asDouble();
  if (inf.isMember("max_context_tokens")) {
    cfg.maxContextTokens = inf["max_context_tokens"].asInt64();
    cfg.maxContextTokensSet = true;  // explicit override (not a silent default)
  }
  // REMOVED knob: "context_window" (message count). The window is the
  // MODEL's context length — resolved from the model catalog, override via
  // max_context_tokens. A stale "context_window" in config warns loudly.
  if (inf.isMember("context_window"))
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
  if (inf.isMember("reserved_context_tokens"))
    Logger::log("config: 'inference.reserved_context_tokens' was replaced "
                "by 'inference.compaction_buffer_tokens' (the tokens kept "
                "free below the model's limit); key ignored",
                Logger::WARN, "config");
  if (inf.isMember("compaction_buffer_tokens"))
    cfg.reservedContextTokens = inf["compaction_buffer_tokens"].asInt64();
  // The memory CAPTURE (the 2026-11-16 memory system redesign, phase 4 ✓):
  // the distiller thread ✓ — ON by default ✓ (the spec ✓). The operator
  // turns it off when the extra LLM call is not wanted ✓.
  if (inf.isMember("memory_capture"))
    cfg.memoryCapture = inf["memory_capture"].asBool();
  // Requests ship stream:true ONLY when streaming is explicitly enabled.
  if (inf.isMember("stream")) cfg.stream = inf["stream"].asBool();
  // Carrier for provider-block inheritance (see applyProviderBlock): the
  // top-level `stream` is the rotation-wide DEFAULT for send_stream, so
  // mirror it BEFORE the providers loop runs.
  cfg.sendStream = cfg.stream;
  // Reasoning knobs: settable ONCE at the top level for the whole rotation
  // (per-provider blocks override). LlamaConfig carries them so
  // applyProviderBlock can inherit the same way temperature etc. do —
  // a per-provider copy is what actually ships in requests.
  if (inf.isMember("reasoning_effort"))
    cfg.reasoningEffort = inf["reasoning_effort"].asString();
  // GLM clear_thinking: rotation-wide default, inherited by every provider
  // block (applyProviderBlock), overridable per-provider.
  if (inf.isMember("clear_thinking"))
    cfg.clearThinking = inf["clear_thinking"].asBool();
  if (inf.isMember("send_clear_thinking"))
    cfg.sendClearThinking = inf["send_clear_thinking"].asBool();
  // Silent-stream stall budget: rotation-wide default for both zombie
  // guards (LOW_SPEED + appdata clock). Reasoning endpoints with minute-scale
  // TTFB raise this once here instead of per provider.
  if (inf.isMember("stall_timeout_s"))
    cfg.stallTimeoutS = inf["stall_timeout_s"].asInt();
  // Native OpenAI tool calling: rotation-wide default (industry standard;
  // per-provider overrides). true = tools+tool_choice shipped, envelope
  // response_format dropped, prose replies are final.
  if (inf.isMember("send_native_tools"))
    cfg.sendNativeTools = inf["send_native_tools"].asBool();
  if (inf.isMember("reasoning_budget_tokens"))
    cfg.reasoningBudgetTokens = inf["reasoning_budget_tokens"].asInt64();
  if (inf.isMember("reasoning_budget_param"))
    cfg.reasoningBudgetParam = inf["reasoning_budget_param"].asString();
  if (inf.isMember("send_reasoning_budget"))
    cfg.sendReasoningBudget = inf["send_reasoning_budget"].asBool();
  if (inf.isMember("providers") && inf["providers"].isArray()) {
    cfg.providers.clear();
    for (const auto& p : inf["providers"]) {
      nexus::Provider prov;  // defaults; per-provider overrides win
      applyProviderBlock(p, prov, cfg);
      cfg.providers.push_back(prov);
    }
    if (cfg.model.empty() && !cfg.providers.empty() &&
        !cfg.providers.front().model.empty()) {
      cfg.model = cfg.providers.front().model;
    }
  }
}

#ifdef HAVE_VALIJSON
// Validate the merged config against schemas/config.schema.json. A missing
// schema file degrades to structural-only validation (parse already ran);
// a schema that EXISTS but rejects the config is fatal — bad knobs must not
// reach LlamaClient.
bool validateAgainstSchema(const Json::Value& merged) {
  std::ifstream sf("schemas/config.schema.json");
  if (!sf.is_open()) {
    Logger::log("config schema file not found; skipping valijson check", Logger::WARN, "config");
    return true;
  }
  Json::Value schemaJson;
  Json::CharReaderBuilder rb;
  std::string errs;
  if (!Json::parseFromStream(rb, sf, &schemaJson, &errs)) {
    Logger::log("config schema parse error: " + errs, Logger::ERROR, "config");
    return false;
  }
  try {
    valijson::Schema schema;
    valijson::SchemaParser parser;
    valijson::adapters::JsonCppAdapter schemaAdapter(schemaJson);
    parser.populateSchema(schemaAdapter, schema);

    valijson::Validator validator;
    valijson::ValidationResults results;
    valijson::adapters::JsonCppAdapter configAdapter(merged);
    if (!validator.validate(schema, configAdapter, &results)) {
      for (const auto& e : results) {
        std::string pointer;
        for (const auto& c : e.context) {
          pointer += "/" + c;
        }
        Logger::log("config schema violation at '" + pointer +
                        "': " + e.description,
                    Logger::ERROR, "config");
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
bool validateAgainstSchema(const Json::Value&) { return true; }
#endif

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

bool loadConfig(const std::string& path, const std::string& overlayPath, Config& out) {
  Json::Value base(Json::objectValue), overlay(Json::objectValue);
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
  Json::Value merged = base;
  if (haveOverlay) {
    for (const auto& k : overlay.getMemberNames()) merged[k] = overlay[k];
  }

  if (!validateAgainstSchema(merged)) return false;

  // System prompt comes from a .md template file (kimi-code style), not an
  // inline config string. Absent/missing path degrades to an empty prompt —
  // no fallback persona lives in code.
  out.systemPrompt =
      renderSystemPrompt(merged.get("system_prompt_path", "").asString());
  out.dbPath = merged.get("db_path", out.dbPath).asString();
  // Tool-plugin paths (optional; defaults in config.h).
  if (merged.isMember("tools_config_path"))
    out.toolsConfigPath = merged["tools_config_path"].asString();
  if (merged.isMember("tools_lib_dir"))
    out.toolsLibDir = merged["tools_lib_dir"].asString();
  out.theme = merged.get("theme", out.theme).asString();
  // MCP serve surface: non-empty array REPLACES the curated defaults;
  // absent or empty leaves the curated list (empty vector = defaults).
  if (merged.isMember("mcp") && merged["mcp"].isObject()) {
    const Json::Value& expose = merged["mcp"].get("expose", Json::Value());
    if (expose.isArray()) {
      out.mcpExpose.clear();
      for (const auto& name : expose) {
        if (name.isString()) out.mcpExpose.push_back(name.asString());
      }
    }
  }
  // MCP inbound servers (Stage 2): keyed objects; `command` required
  // (schema-enforced), the rest defaulted in the struct.
  if (merged.isMember("mcp_servers") && merged["mcp_servers"].isObject()) {
    for (const auto& key : merged["mcp_servers"].getMemberNames()) {
      const Json::Value& sc = merged["mcp_servers"][key];
      if (!sc.isObject()) continue;
      McpServerConfig cfg;
      cfg.command = sc.get("command", "").asString();
      const Json::Value& args = sc.get("args", Json::Value());
      if (args.isArray())
        for (const auto& a : args)
          if (a.isString()) cfg.args.push_back(a.asString());
      const Json::Value& env = sc.get("env", Json::Value());
      if (env.isObject())
        for (const auto& k : env.getMemberNames())
          if (env[k].isString()) cfg.env[k] = env[k].asString();
      cfg.enabled = sc.get("enabled", true).asBool();
      const Json::Value& allow = sc.get("allow", Json::Value());
      if (allow.isArray())
        for (const auto& a : allow)
          if (a.isString()) cfg.allow.push_back(a.asString());
      if (sc.isMember("timeout_ms") && sc["timeout_ms"].isIntegral())
        cfg.timeoutMs = sc["timeout_ms"].asInt();
      out.mcpServers[key] = std::move(cfg);
    }
  }
  if (merged.isMember("permissions") && merged["permissions"].isObject()) {
    const Json::Value& perm = merged["permissions"];
    if (perm.isMember("mode") && perm["mode"].isString())
      out.permissionMode = perm["mode"].asString();
    if (perm.isMember("gated_tools") && perm["gated_tools"].isArray()) {
      out.permissionGatedTools.clear();
      for (const auto& t : perm["gated_tools"])
        if (t.isString()) out.permissionGatedTools.push_back(t.asString());
    }
  }
  if (merged.isMember("subagent") && merged["subagent"].isObject()) {
    const Json::Value& sa = merged["subagent"];
    if (sa.isMember("max_parallel") && sa["max_parallel"].isIntegral())
      out.subagent.maxParallel = sa["max_parallel"].asInt();
    if (sa.isMember("max_depth") && sa["max_depth"].isIntegral())
      out.subagent.maxDepth = sa["max_depth"].asInt();
  }
  applyInference(merged.get("inference", Json::Value()), out.llama);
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

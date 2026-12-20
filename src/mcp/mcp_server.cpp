// Stage-1 outbound MCP server implementation — see mcp_server.h for the
// contract. Protocol notes (validated against a real MCP client, the
// Claude Code source): tools/list entries are {name, description,
// inputSchema}; `annotations` is optional and ignored by clients when
// absent (our vestigial admin_only is NOT mapped). tools/call results are
// {content:[{type:"text",text}], isError} — clients surface isError by
// throwing with the first content block's text.

#include "mcp/mcp_server.h"

#include <algorithm>
#include <set>

#include <istream>
#include <ostream>

#include "core/logger.hpp"
#include "tools/job_registry.h"
#include "tools/skill_manager.h"
#include "tools/tool_manager.h"

namespace mcp {
namespace {

// MCP protocol versions we can speak; anything else is answered with the
// newest we know (spec: echo the client's version when we support it).
const char* kLatestKnownVersion = "2025-06-18";
const std::set<std::string> kKnownVersions = {
    "2025-06-18", "2025-03-26", "2024-11-05"};

// Method extraction that tolerates non-string `method` members (a
// non-string method is a malformed request, never an exception site).
std::string methodAsString(const rapidjson::Value& msg) {
  return nexus::getString(msg, "method");
}

/// A response skeleton with jsonrpc + a DEEP COPY of the request's id (the
/// id node belongs to the parsed request document; the response owns its
/// own tree).
rapidjson::Document baseResponse(const rapidjson::Value& id) {
  rapidjson::Document resp;
  resp.SetObject();
  auto& alloc = resp.GetAllocator();
  resp.AddMember("jsonrpc", nexus::makeString("2.0", alloc), alloc);
  rapidjson::Value idCopy;
  idCopy.CopyFrom(id, alloc);
  resp.AddMember("id", idCopy, alloc);
  return resp;
}

rapidjson::Document errorResult(const rapidjson::Value& id, int code,
                                const std::string& msg) {
  rapidjson::Document resp = baseResponse(id);
  auto& alloc = resp.GetAllocator();
  rapidjson::Value err(rapidjson::kObjectType);
  err.AddMember("code", nexus::makeInt(code), alloc);
  err.AddMember("message", nexus::makeString(msg, alloc), alloc);
  resp.AddMember("error", err, alloc);
  return resp;
}

}  // namespace

const std::vector<std::string>& McpServer::defaultExpose() {
  static const std::vector<std::string> kDefault = {
      "edit_file",  "glob",      "grep",      "job_kill",  "job_list",
      "job_output", "read_file", "remember",  "shell",     "think",
      "todo",       "web_fetch", "web_search", "write_file"};
  return kDefault;
}

McpServer::McpServer(std::shared_ptr<nexus::ToolManager> tm,
                     const std::vector<std::string>& exposeList)
    : tm_(std::move(tm)),
      jobs_(std::make_shared<nexus::JobRegistry>()),
      skills_(std::make_shared<nexus::SkillManager>()) {
  // Serve-mode state seeding: jobs (pumped at request boundaries in
  // run()), the real skill registry (read-only disk discovery — ready
  // if `skill` is ever exposed), and the fixed owner-session fence.
  // NOT seeded HERE: ContextManager — the serve HOST opens the shared DB
  // and hands it to tm (2026-11-01 history/memory bridge); ask handler,
  // self-prompt handler, subagent runner stay actor-coupled and unseeded.
  if (tm_) {
    tm_->setJobRegistry(jobs_);
    tm_->setSkillManager(skills_);
    tm_->setSession("mcp");
    tm_->pushStateToPlugins();
  }
  if (exposeList.empty()) {
    exposed_ = defaultExpose();
  } else {
    exposed_ = exposeList;
    std::sort(exposed_.begin(), exposed_.end());
    exposed_.erase(std::unique(exposed_.begin(), exposed_.end()),
                   exposed_.end());
  }
  // Drop names absent from the loaded manifest (warning, not fatal — a
  // stale config must not take the whole surface down).
  std::vector<std::string> keep;
  keep.reserve(exposed_.size());
  for (const auto& name : exposed_) {
    // Loaded, not just manifest-listed: a tool whose .so failed to dlopen
    // must not be advertised (honest tools/list beats a dead surface).
    if (tm_ && tm_->isToolLoaded(name)) {
      keep.push_back(name);
    } else {
      Logger::log("[mcp] expose: dropping tool '" + name +
                      "' (not in manifest or plugin failed to load)",
                  Logger::WARN, "mcp");
    }
  }
  exposed_ = std::move(keep);
}

std::optional<std::string> McpServer::handleLine(const std::string& line) {
  rapidjson::Document msg;
  if (!nexus::parseJson(line, msg) || !msg.IsObject()) {
    // Malformed / non-object line: answer with id null, keep the session.
    return nexus::serializeJson(
        errorResult(rapidjson::Value(), -32600, "Invalid Request"));
  }

  // Backstop: ANY residual exception (a malformed shape we failed to
  // pre-guard) degrades to -32600 instead of aborting the serve process —
  // one bad line must never take the server down.
  try {
  // JSON-RPC: no `id` member -> notification; never answered.
  if (!msg.HasMember("id")) {
    const std::string method = methodAsString(msg);
    if (method == "notifications/initialized") {
      // The client's half of the handshake; initialize already flipped
      // our state — accept and stay silent.
    }
    // Unknown notifications (cancelled, etc.): silently dropped (Stage 1
    // executes serially; there is nothing to cancel mid-line).
    return std::nullopt;
  }

  const rapidjson::Value& id = msg["id"];
  const std::string method = methodAsString(msg);
  // Non-object params (number/array/string/bool) degrade to {} — the
  // request then fails schema-shaped (e.g. tools/call -32602 name
  // missing), never an exception. Mirrors the arguments coercion.
  rapidjson::Value emptyParams(rapidjson::kObjectType);
  const rapidjson::Value& params =
      (msg.HasMember("params") && msg["params"].IsObject()) ? msg["params"]
                                                            : emptyParams;

  if (method == "initialize") {
    initialized_ = true;
    std::string version = kLatestKnownVersion;
    const std::string requested =
        nexus::getString(params, "protocolVersion");
    if (kKnownVersions.count(requested) > 0) version = requested;
    rapidjson::Document resp = baseResponse(id);
    auto& alloc = resp.GetAllocator();
    rapidjson::Value result(rapidjson::kObjectType);
    result.AddMember("protocolVersion", nexus::makeString(version, alloc),
                     alloc);
    {
      rapidjson::Value caps(rapidjson::kObjectType);
      caps.AddMember("tools", rapidjson::Value(rapidjson::kObjectType), alloc);
      result.AddMember("capabilities", caps, alloc);
    }
    {
      rapidjson::Value info(rapidjson::kObjectType);
      info.AddMember("name", nexus::makeString("nexus-agent", alloc), alloc);
      info.AddMember("version", nexus::makeString("dev", alloc), alloc);
      result.AddMember("serverInfo", info, alloc);
    }
    resp.AddMember("result", result, alloc);
    return nexus::serializeJson(resp);
  }

  if (method == "ping") {
    rapidjson::Document resp = baseResponse(id);
    auto& alloc = resp.GetAllocator();
    resp.AddMember("result", rapidjson::Value(rapidjson::kObjectType), alloc);
    return nexus::serializeJson(resp);
  }

  if (method == "tools/list") {
    if (!initialized_) {
      return nexus::serializeJson(
          errorResult(id, -32002, "Server not initialized"));
    }
    rapidjson::Document resp = baseResponse(id);
    auto& alloc = resp.GetAllocator();
    rapidjson::Value tools(rapidjson::kArrayType);
    for (const auto& name : exposed_) {
      const nexus::ToolDefinition* def = tm_ ? tm_->getTool(name) : nullptr;
      if (!def || !tm_->isToolLoaded(name))
        continue;  // dropped or unloadable after construction
      rapidjson::Value entry(rapidjson::kObjectType);
      entry.AddMember("name", nexus::makeString(def->name, alloc), alloc);
      entry.AddMember("description", nexus::makeString(def->description, alloc),
                      alloc);
      // verbatim JSON-Schema (a missing schema advertises an empty object,
      // never a null the client cannot parse)
      rapidjson::Value schema;
      if (def->parameters.IsObject()) {
        schema.CopyFrom(def->parameters, alloc);
      } else {
        schema.SetObject();
      }
      entry.AddMember("inputSchema", schema, alloc);
      tools.PushBack(entry, alloc);
    }
    rapidjson::Value result(rapidjson::kObjectType);
    result.AddMember("tools", tools, alloc);
    resp.AddMember("result", result, alloc);
    return nexus::serializeJson(resp);
  }

  if (method == "tools/call") {
    if (!initialized_) {
      return nexus::serializeJson(
          errorResult(id, -32002, "Server not initialized"));
    }
    const std::string name = nexus::getString(params, "name");
    if (name.empty()) {
      return nexus::serializeJson(
          errorResult(id, -32602, "Invalid params: name"));
    }
    // arguments is optional per MCP; anything absent or non-object
    // becomes {} and flows into schema validation (which produces the
    // model-facing "Error:" for missing required fields).
    rapidjson::Value emptyArgs(rapidjson::kObjectType);
    const rapidjson::Value& args =
        (params.HasMember("arguments") && params["arguments"].IsObject())
            ? params["arguments"]
            : emptyArgs;

    const std::string result = tm_->executeTool(name, args);
    const bool isError = result.rfind("Error:", 0) == 0;

    rapidjson::Document resp = baseResponse(id);
    auto& alloc = resp.GetAllocator();
    rapidjson::Value textBlock(rapidjson::kObjectType);
    textBlock.AddMember("type", nexus::makeString("text", alloc), alloc);
    // envelope JSON or "Error: ..." — verbatim
    textBlock.AddMember("text", nexus::makeString(result, alloc), alloc);
    rapidjson::Value content(rapidjson::kArrayType);
    content.PushBack(textBlock, alloc);
    rapidjson::Value out(rapidjson::kObjectType);
    out.AddMember("content", content, alloc);
    out.AddMember("isError", nexus::makeBool(isError), alloc);
    resp.AddMember("result", out, alloc);
    return nexus::serializeJson(resp);
  }

  return nexus::serializeJson(
      errorResult(id, -32601, "Method not found: " + method));
  } catch (...) {
    return nexus::serializeJson(
        errorResult(rapidjson::Value(), -32600, "Invalid Request"));
  }
}

int McpServer::run(std::istream& in, std::ostream& out) {
  // Memory fence: a single line is capped at 1 MiB. Accumulation stops
  // at the cap but the rest of the line is drained to its newline so
  // the next message stays in frame.
  static constexpr size_t kMaxLineBytes = 1 << 20;
  for (;;) {
    if (stopRequested_) break;
    std::string line;
    bool oversized = false;
    bool sawEof = false;
    int c = std::char_traits<char>::eof();
    while ((c = in.rdbuf()->sbumpc()) != std::char_traits<char>::eof()) {
      if (c == '\n') break;
      if (line.size() < kMaxLineBytes) {
        line.push_back(static_cast<char>(c));
      } else {
        oversized = true;
      }
    }
    if (c == std::char_traits<char>::eof()) sawEof = true;
    if (line.empty() && !oversized && sawEof) break;  // clean EOF

    if (oversized) {
      out << nexus::serializeJson(
                 errorResult(rapidjson::Value(), -32600,
                             "Invalid Request: line exceeds 1 MiB"))
          << '\n';
      out.flush();
    } else {
      if (jobs_) jobs_->pump();  // request boundary: settle job state
      auto resp = handleLine(line);
      if (resp.has_value()) {
        out << *resp << '\n';
        out.flush();
      }
      if (jobs_) jobs_->pump();  // post-request: settle just-exited jobs
    }
    if (sawEof) break;
  }
  if (jobs_) jobs_->killAll();  // blocking TERM->KILL reap; dtor parity
  return 0;
}

}  // namespace mcp

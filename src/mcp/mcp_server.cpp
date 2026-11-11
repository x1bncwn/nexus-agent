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

#include <json/json.h>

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

std::string serialize(const Json::Value& v) {
  Json::StreamWriterBuilder b;
  b["indentation"] = "";
  b["commentStyle"] = "None";
  return Json::writeString(b, v);
}

// Method extraction that tolerates non-string `method` members (a
// non-string method is a malformed request, never a throw site — jsoncpp
// asString() throws on array/object).
std::string methodAsString(const Json::Value& msg) {
  const Json::Value m = msg.get("method", Json::Value(""));
  return m.isString() ? m.asString() : std::string();
}

Json::Value errorResult(Json::Value id, int code, const std::string& msg) {
  Json::Value err;
  err["code"] = code;
  err["message"] = msg;
  Json::Value resp;
  resp["jsonrpc"] = "2.0";
  resp["id"] = std::move(id);
  resp["error"] = std::move(err);
  return resp;
}

}  // namespace

const std::vector<std::string>& McpServer::defaultExpose() {
  static const std::vector<std::string> kDefault = {
      "edit_file",  "glob",      "grep",      "history",   "job_kill",  "job_list",
      "job_output", "read_file", "remember",  "shell",     "think",      "todo",
      "web_fetch",  "web_search", "write_file"};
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
  Json::CharReaderBuilder rb;
  std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
  Json::Value msg;
  std::string errs;
  if (!reader->parse(line.data(), line.data() + line.size(), &msg, &errs) ||
      !msg.isObject()) {
    // Malformed / non-object line: answer with id null, keep the session.
    return serialize(errorResult(Json::Value(), -32600, "Invalid Request"));
  }

  // Backstop: ANY residual jsoncpp throw (a malformed shape we failed to
  // pre-guard) degrades to -32600 instead of aborting the serve process —
  // one bad line must never take the server down.
  try {
  // JSON-RPC: no `id` member -> notification; never answered.
  if (!msg.isMember("id")) {
    const std::string method = methodAsString(msg);
    if (method == "notifications/initialized") {
      // The client's half of the handshake; initialize already flipped
      // our state — accept and stay silent.
    }
    // Unknown notifications (cancelled, etc.): silently dropped (Stage 1
    // executes serially; there is nothing to cancel mid-line).
    return std::nullopt;
  }

  const Json::Value id = msg["id"];
  const std::string method = methodAsString(msg);
  // Non-object params (number/array/string/bool) degrade to {} — the
  // request then fails schema-shaped (e.g. tools/call -32602 name
  // missing), never a throw. Mirrors the arguments coercion.
  Json::Value params = msg.get("params", Json::Value(Json::objectValue));
  if (!params.isObject()) params = Json::Value(Json::objectValue);

  if (method == "initialize") {
    initialized_ = true;
    std::string version = kLatestKnownVersion;
    const Json::Value requested = params.get("protocolVersion", "");
    if (requested.isString() &&
        kKnownVersions.count(requested.asString()) > 0) {
      version = requested.asString();
    }
    Json::Value caps;
    caps["tools"] = Json::Value(Json::objectValue);
    Json::Value info;
    info["name"] = "nexus-agent";
    info["version"] = "dev";
    Json::Value result;
    result["protocolVersion"] = version;
    result["capabilities"] = std::move(caps);
    result["serverInfo"] = std::move(info);
    Json::Value resp;
    resp["jsonrpc"] = "2.0";
    resp["id"] = id;
    resp["result"] = std::move(result);
    return serialize(resp);
  }

  if (method == "ping") {
    Json::Value resp;
    resp["jsonrpc"] = "2.0";
    resp["id"] = id;
    resp["result"] = Json::Value(Json::objectValue);
    return serialize(resp);
  }

  if (method == "tools/list") {
    if (!initialized_) {
      return serialize(
          errorResult(id, -32002, "Server not initialized"));
    }
    Json::Value tools(Json::arrayValue);
    for (const auto& name : exposed_) {
      const nexus::ToolDefinition* def = tm_ ? tm_->getTool(name) : nullptr;
      if (!def || !tm_->isToolLoaded(name))
        continue;  // dropped or unloadable after construction
      Json::Value entry;
      entry["name"] = def->name;
      entry["description"] = def->description;
      entry["inputSchema"] = def->parameters;  // verbatim JSON-Schema
      tools.append(std::move(entry));
    }
    Json::Value result;
    result["tools"] = std::move(tools);
    Json::Value resp;
    resp["jsonrpc"] = "2.0";
    resp["id"] = id;
    resp["result"] = std::move(result);
    return serialize(resp);
  }

  if (method == "tools/call") {
    if (!initialized_) {
      return serialize(errorResult(id, -32002, "Server not initialized"));
    }
    const Json::Value name = params.get("name", Json::Value());
    if (!name.isString() || name.asString().empty()) {
      return serialize(errorResult(id, -32602, "Invalid params: name"));
    }
    // arguments is optional per MCP; anything absent or non-object
    // becomes {} and flows into schema validation (which produces the
    // model-facing "Error:" for missing required fields).
    Json::Value args = params.get("arguments", Json::Value(Json::objectValue));
    if (!args.isObject()) args = Json::Value(Json::objectValue);

    const std::string result = tm_->executeTool(name.asString(), args);
    const bool isError = result.rfind("Error:", 0) == 0;

    Json::Value textBlock;
    textBlock["type"] = "text";
    textBlock["text"] = result;  // envelope JSON or "Error: ..." — verbatim
    Json::Value content(Json::arrayValue);
    content.append(std::move(textBlock));
    Json::Value out;
    out["content"] = std::move(content);
    out["isError"] = isError;
    Json::Value resp;
    resp["jsonrpc"] = "2.0";
    resp["id"] = id;
    resp["result"] = std::move(out);
    return serialize(resp);
  }

  return serialize(errorResult(id, -32601, "Method not found: " + method));
  } catch (const Json::Exception&) {
    return serialize(errorResult(Json::Value(), -32600, "Invalid Request"));
  } catch (...) {
    return serialize(errorResult(Json::Value(), -32600, "Invalid Request"));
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
      out << serialize(errorResult(Json::Value(), -32600,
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

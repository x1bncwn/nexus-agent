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

#include "core/logger.hpp"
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
      "edit_file",  "glob",      "grep",      "job_kill",  "job_list",
      "job_output", "read_file", "shell",     "think",      "todo",
      "web_fetch",  "web_search", "write_file"};
  return kDefault;
}

McpServer::McpServer(std::shared_ptr<nexus::ToolManager> tm,
                     const std::vector<std::string>& exposeList)
    : tm_(std::move(tm)) {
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
    if (tm_ && tm_->getTool(name)) {
      keep.push_back(name);
    } else {
      Logger::log("[mcp] expose: dropping unknown tool name '" + name + "'",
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

  // JSON-RPC: no `id` member -> notification; never answered.
  if (!msg.isMember("id")) {
    const std::string method = msg.get("method", "").asString();
    if (method == "notifications/initialized") {
      // The client's half of the handshake; initialize already flipped
      // our state — accept and stay silent.
    }
    // Unknown notifications (cancelled, etc.): silently dropped (Stage 1
    // executes serially; there is nothing to cancel mid-line).
    return std::nullopt;
  }

  const Json::Value id = msg["id"];
  const std::string method = msg.get("method", "").asString();
  const Json::Value params = msg.get("params", Json::Value(Json::objectValue));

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
      if (!def) continue;  // dropped from the manifest after construction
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
}

}  // namespace mcp

// The typed session log's PROJECTION (Phase 2, 2026-11-12): the surface ->
// the provider's messages.
#include "core/session_projection.h"

#include <json/json.h>

namespace nexus {

namespace {

/// The message's text out of the node's payload. The payload's shape is
/// {"role":...,"message":{"content":...}} (the vocabulary's) — the
/// content may be a string or a block array (the tool-call blocks live
/// there ✓).
std::string contentOf(const Json::Value& payload) {
  const Json::Value& msg = payload.isMember("message") ? payload["message"]
                                                        : payload;
  if (msg.isMember("content")) {
    const Json::Value& c = msg["content"];
    if (c.isString()) return c.asString();
    if (c.isArray()) {
      std::string out;
      for (const auto& block : c) {
        if (block.isObject() && block.isMember("text"))
          out += block["text"].asString();
      }
      return out;
    }
  }
  if (msg.isMember("content")) return msg["content"].asString();
  return std::string();
}

/// The assistant's tool-call entries (the JSON array the native transport
/// ships). Phase 3's pairing consumes them ✓.
std::string toolCallsOf(const Json::Value& payload) {
  const Json::Value& msg = payload.isMember("message") ? payload["message"]
                                                        : payload;
  const Json::Value& c = msg["content"];
  if (!c.isArray()) return std::string();
  Json::Value calls(Json::arrayValue);
  for (const auto& block : c) {
    if (block.isObject() && block.isMember("toolCall")) {
      calls.append(block["toolCall"]);
    }
  }
  if (calls.empty()) return std::string();
  Json::StreamWriterBuilder w;
  w["indentation"] = "";
  return Json::writeString(w, calls);
}

}  // namespace

std::vector<ProjectedMessage> projectSurface(const FoldResult& fold) {
  std::vector<ProjectedMessage> out;
  out.reserve(fold.nodes.size());
  Json::CharReaderBuilder reader;
  for (const auto& node : fold.nodes) {
    Json::Value payload;
    std::string errs;
    {
      std::istringstream stream(node.data);
      Json::parseFromStream(reader, stream, &payload, &errs);
    }
    if (!payload.isObject()) continue;
    ProjectedMessage m;
    m.seq = node.seq;
    if (node.type == "tool/result") {
      // THE PAIRING (Phase 3): the result is a role=tool message with its
      // tool_call_id — the model sees its own call and the answer (the
      // legacy folded rows could not express that ✓).
      m.role = "tool";
      const Json::Value& msg = payload.isMember("message") ? payload["message"]
                                                            : payload;
      m.content = contentOf(payload);
      if (msg.isMember("toolCallId"))
        m.toolCallId = msg["toolCallId"].asString();
      if (msg.isMember("name")) m.name = msg["name"].asString();
    } else if (node.type == "system/message") {
      m.role = "system";
      m.content = contentOf(payload);
    } else if (node.type == "developer/message") {
      m.role = "developer";
      m.content = contentOf(payload);
    } else if (node.type == "assistant/message") {
      m.role = "assistant";
      m.content = contentOf(payload);
      m.toolCalls = toolCallsOf(payload);
    } else {
      m.role = "user";
      m.content = contentOf(payload);
    }
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace nexus

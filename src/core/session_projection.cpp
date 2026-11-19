// The typed session log's PROJECTION (Phase 2, 2026-11-12): the surface ->
// the provider's messages.
#include "core/session_projection.h"

#include <json/json.h>

#include "core/tool_output.h"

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

/// Does the assistant's tool-call array carry a call with this id? The
/// PAIRING GUARD: a `role=tool` message is only valid when the assistant
/// message that precedes it declares the matching tool call (the
/// provider's rule ✓ — an orphan tool message is an HTTP 400 ✓).
bool assistantCallsId(const std::string& toolCallsJson,
                      const std::string& callId) {
  if (toolCallsJson.empty() || callId.empty()) return false;
  Json::CharReaderBuilder reader;
  Json::Value calls;
  std::string errs;
  std::istringstream stream(toolCallsJson);
  if (!Json::parseFromStream(reader, stream, &calls, &errs)) return false;
  if (!calls.isArray()) return false;
  for (const auto& call : calls) {
    if (call.isObject() && call.isMember("id") &&
        call["id"].asString() == callId)
      return true;
  }
  return false;
}

/// The nearest preceding ASSISTANT message (the tool messages between it
/// and this result are skipped ✓ — parallel calls share one assistant ✓).
const ProjectedMessage* pairingAssistant(
    const std::vector<ProjectedMessage>& out) {
  for (auto it = out.rbegin(); it != out.rend(); ++it) {
    if (it->role == "assistant") return &(*it);
    if (it->role != "tool") return nullptr;  // a user/system row ends the pairing
  }
  return nullptr;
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
      //
      // THE GUARD: only when the preceding assistant DECLARES that call ✓
      // — the provider rejects an orphan tool message (HTTP 400 ✓ — the
      // live defect ✓). An unpaired result (a backfilled legacy row ✓, an
      // event written before the native pairing ✓) rides as the folded
      // user row instead ✓ — the legacy shape ✓ — so the request stays
      // VALID ✓.
      const Json::Value& msg = payload.isMember("message") ? payload["message"]
                                                            : payload;
      const std::string callId =
          msg.isMember("toolCallId") ? msg["toolCallId"].asString() : "";
      const ProjectedMessage* assistant = pairingAssistant(out);
      const bool paired =
          assistant && assistantCallsId(assistant->toolCalls, callId);
      if (paired) {
        m.role = "tool";
        m.toolCallId = callId;
      } else {
        m.role = "user";
      }
      // THE MODEL'S COPY IS BOUNDED (2026-11-14): the tool output's inline
      // size is capped ✓ (16 KiB ✓ — the measured cap ✓) — the LOG keeps
      // the full output ✓ (the record is complete ✓). The head AND the
      // tail survive ✓ (the file's start ✓ and the shell's errors + its
      // spill marker ✓).
      m.content = nexus::truncateToolResult(contentOf(payload));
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
    // THE SEED'S DESCRIPTOR (2026-11-19 — the single child path): the seed
    // event's payload carries the handoff's identity as STRUCTURED data ✓
    // — the format id ✓, the fact count ✓, the checkpoint flag ✓, the
    // digest ✓. The request-shape log reads THESE fields ✓ (no text
    // matching anywhere on this path ✓).
    if (payload.isMember("seed") && payload["seed"].isObject()) {
      const Json::Value& s = payload["seed"];
      m.seedFormat = s.get("format", "").asString();
      m.seedFacts = s.get("facts", 0).asInt64();
      m.seedHasCheckpoint = s.get("checkpoint", false).asBool();
      m.seedDigest = s.get("digest", "").asString();
    }
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace nexus

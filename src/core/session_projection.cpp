// The typed session log's PROJECTION (Phase 2, 2026-11-12): the surface ->
// the provider's messages.
#include "core/session_projection.h"

#include "core/json_util.h"
#include "core/tool_output.h"

namespace nexus {

namespace {

/// The message's text out of the node's payload. The payload's shape is
/// {"role":...,"message":{"content":...}} (the vocabulary's) — the
/// content may be a string or a block array (the tool-call blocks live
/// there ✓).
std::string contentOf(const rapidjson::Value& payload) {
  const rapidjson::Value& msg =
      (payload.IsObject() && payload.HasMember("message")) ? payload["message"]
                                                           : payload;
  if (msg.IsObject() && msg.HasMember("content")) {
    const rapidjson::Value& c = msg["content"];
    if (c.IsString())
      return std::string(c.GetString(), c.GetStringLength());
    if (c.IsArray()) {
      std::string out;
      for (const auto& block : c.GetArray()) {
        if (block.IsObject() && block.HasMember("text") &&
            block["text"].IsString())
          out += std::string(block["text"].GetString(),
                             block["text"].GetStringLength());
      }
      return out;
    }
  }
  return std::string();
}

/// The assistant's tool calls, parsed ONCE from the log's toolCall blocks
/// (the native entries the round wrote). A block that fails the structural
/// gate is skipped — the projection is best-effort, and the pairing guard
/// below then refuses to address a result to it (the safe direction).
///
/// THE BLOCK INDEX IS THE ENTRY INDEX (the call-id contract,
/// assistant_reply.h): the live round's log writer emits one toolCall
/// block per call, in call order, so block i IS entry i — a call whose id
/// the provider omitted synthesizes "call_<i>" on BOTH paths (the live
/// parse and this replay parse) and the pairing guard addresses the
/// result identically (the live/replay parity pin,
/// tests/test_assistant_reply.cpp).
void toolCallsOf(const rapidjson::Value& payload,
                 std::vector<ToolCall>& out) {
  const rapidjson::Value& msg =
      (payload.IsObject() && payload.HasMember("message")) ? payload["message"]
                                                           : payload;
  if (!msg.IsObject() || !msg.HasMember("content")) return;
  const rapidjson::Value& c = msg["content"];
  if (!c.IsArray()) return;
  std::size_t blockIndex = 0;
  for (const auto& block : c.GetArray()) {
    if (!block.IsObject() || !block.HasMember("toolCall")) continue;
    ToolCall call;
    std::string err;
    if (parseNativeToolCallEntry(block["toolCall"], blockIndex, call, err))
      out.push_back(std::move(call));
    ++blockIndex;
  }
}

/// Does the assistant's tool-call array carry a call with this id? The
/// PAIRING GUARD: a `role=tool` message is only valid when the assistant
/// message that precedes it declares the matching tool call (the
/// provider's rule ✓ — an orphan tool message is an HTTP 400 ✓).
bool assistantCallsId(const std::vector<ToolCall>& calls,
                      const std::string& callId) {
  if (callId.empty()) return false;
  for (const auto& call : calls)
    if (call.id == callId) return true;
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
  for (const auto& node : fold.nodes) {
    rapidjson::Document payload;
    if (!parseJson(node.data, payload) || !payload.IsObject()) continue;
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
      const rapidjson::Value& msg =
          payload.HasMember("message") ? payload["message"] : payload;
      const std::string callId = getString(msg, "toolCallId");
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
      m.name = getString(msg, "name");
      // THE MODEL-VISIBLE RESULT (the think-tool finding, 2026-12-23): the
      // replay reconstructs the model's context from the log — the think ack
      // ("noted.") must NOT ride it (the model INTERPRETED it as user input
      // and answered the ack). The tool name is right here, so the same
      // decoupling as the live round applies: think → empty; everything else
      // rides (bounded). The UI is unaffected — it paints from the log EVENTS
      // (which keep "noted.").
      m.content = nexus::modelVisibleToolResult(
          m.name, nexus::truncateToolResult(contentOf(payload)));
    } else if (node.type == "system/message") {
      m.role = "system";
      m.content = contentOf(payload);
    } else if (node.type == "developer/message") {
      m.role = "developer";
      m.content = contentOf(payload);
    } else if (node.type == "assistant/message") {
      m.role = "assistant";
      m.content = contentOf(payload);
      toolCallsOf(payload, m.toolCalls);
      // THE REASONING LIFT (2026-12-26 reasoning mirror, Task 3) — the
      // event's top-level `reasoning` member (a string); legacy events lack
      // it → empty (the pre-migration pin). Guarded member access: a
      // corrupt row never breaks a resume.
      if (payload.HasMember("reasoning") && payload["reasoning"].IsString())
        m.reasoning.assign(payload["reasoning"].GetString(),
                           payload["reasoning"].GetStringLength());
    } else {
      m.role = "user";
      m.content = contentOf(payload);
    }
    // THE SEED'S DESCRIPTOR (2026-11-19 — the single child path): the seed
    // event's payload carries the handoff's identity as STRUCTURED data ✓
    // — the format id ✓, the fact count ✓, the checkpoint flag ✓, the
    // digest ✓. The request-shape log reads THESE fields ✓ (no text
    // matching anywhere on this path ✓).
    if (payload.HasMember("seed") && payload["seed"].IsObject()) {
      const rapidjson::Value& s = payload["seed"];
      m.seedFormat = getString(s, "format");
      m.seedFacts = getInt64(s, "facts");
      m.seedHasCheckpoint = getBool(s, "checkpoint");
      m.seedDigest = getString(s, "digest");
    }
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace nexus

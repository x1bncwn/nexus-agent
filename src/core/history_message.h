#ifndef NEXUS_HISTORY_MESSAGE_H
#define NEXUS_HISTORY_MESSAGE_H

/** @file history_message.h
 * The ONE history writer (2026-12-04 one-transport-shape plan, Task 6).
 *
 * The live tool round and the projected (replayed) history must emit the
 * SAME provider messages, or the model sees two different conversations
 * depending on whether a session was resumed. Both call these writers:
 *
 *   {"role":"assistant","content":"<prose>","tool_calls":[
 *     {"id":"call_1","type":"function",
 *      "function":{"name":"shell","arguments":"{…}"}}]}
 *   {"role":"tool","tool_call_id":"call_1","content":"<result>"}
 *
 * The result is `role:"tool"` on BOTH carriers — there is no role:"user"
 * result mode and no "Tool results:\n…" prompt hack. The only role:"user"
 * result is the projection's PAIRING GUARD for an orphan (damaged
 * transcript), and that lives in session_projection.cpp, not here.
 * The tool message carries exactly {role, tool_call_id, content} — no
 * `name` member (OpenAI's tool message does not have one).
 *
 * Header-only pure logic; RapidJSON only. Every value is built with the
 * CALLER's allocator — no parse/serialize round-trip anywhere.
 */

#include "core/assistant_reply.h"
#include "core/json_util.h"
#include "core/session_projection.h"

#include <string>
#include <vector>

namespace nexus {

/// Append one native entry {id,type:"function",function:{name,arguments}}
/// to `arr` (an ARRAY value). `arguments` is a JSON-encoded STRING — the
/// OpenAI-native wire form. An EMPTY args object ships as "{}" and NEVER as
/// the empty string: `arguments` must be a JSON-encoded OBJECT, and NVIDIA's
/// request validator rejects `arguments: ""` with HTTP 400
/// `{"message":"Invalid request"}` — which killed every request AFTER a
/// no-argument tool call (verified live 2026-12-08).
inline void appendNativeToolCall(rapidjson::Value& arr,
                                 rapidjson::Value::AllocatorType& alloc,
                                 const ToolCall& call) {
  rapidjson::Value entry(rapidjson::kObjectType);
  entry.AddMember("id", makeString(call.id, alloc), alloc);
  entry.AddMember("type", makeString("function", alloc), alloc);
  rapidjson::Value fn(rapidjson::kObjectType);
  fn.AddMember("name", makeString(call.name, alloc), alloc);
  const std::string args = (call.args.IsObject() && !call.args.ObjectEmpty())
                               ? serializeJson(call.args)
                               : std::string("{}");
  fn.AddMember("arguments", makeString(args, alloc), alloc);
  entry.AddMember("function", fn, alloc);
  arr.PushBack(entry, alloc);
}

/// The native tool-call entries as a JSON array string (the log/compaction
/// rendering of a call list — NOT a whole assistant message).
inline std::string toolCallsJson(const std::vector<ToolCall>& calls) {
  rapidjson::Document arr;
  arr.SetArray();
  auto& alloc = arr.GetAllocator();
  for (const auto& call : calls) appendNativeToolCall(arr, alloc, call);
  return serializeJson(arr);
}

/// Append the assistant turn: role + content + the native tool_calls array
/// (always present, empty for a prose-only turn). The caller's array and
/// allocator own the result; `calls` is only read.
inline void appendAssistantHistoryMessage(
    rapidjson::Value& messages, rapidjson::Value::AllocatorType& alloc,
    const std::string& content, const std::vector<ToolCall>& calls) {
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString("assistant", alloc), alloc);
  msg.AddMember("content", makeString(content, alloc), alloc);
  rapidjson::Value arr(rapidjson::kArrayType);
  for (const auto& call : calls) appendNativeToolCall(arr, alloc, call);
  msg.AddMember("tool_calls", arr, alloc);
  messages.PushBack(msg, alloc);
}

/// Append the assistant turn for a typed reply (the live round's path).
inline void appendAssistantHistoryMessage(
    rapidjson::Value& messages, rapidjson::Value::AllocatorType& alloc,
    const AssistantReply& reply) {
  // THE PARTS UNION on the wire ✓ (2026-12-26): content = the joined Text
  // parts, tool_calls = the ToolCall parts in order. The Reasoning part does
  // NOT ride the wire (the provider knob governs carriage — the mirror plan's
  // Task 4); the projection path keeps its own (content, toolCalls) shape.
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString("assistant", alloc), alloc);
  msg.AddMember("content", makeString(reply.text(), alloc), alloc);
  rapidjson::Value arr(rapidjson::kArrayType);
  for (const auto& part : reply.parts) {
    if (part.kind != AssistantPartKind::ToolCall) continue;
    appendNativeToolCall(arr, alloc, part.call);
  }
  msg.AddMember("tool_calls", arr, alloc);
  messages.PushBack(msg, alloc);
}

/// Append ONE tool result, addressed to its call. Exactly three members.
inline void appendToolResultMessage(rapidjson::Value& messages,
                                    rapidjson::Value::AllocatorType& alloc,
                                    const std::string& toolCallId,
                                    const std::string& result) {
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString("tool", alloc), alloc);
  msg.AddMember("tool_call_id", makeString(toolCallId, alloc), alloc);
  msg.AddMember("content", makeString(result, alloc), alloc);
  messages.PushBack(msg, alloc);
}

/// Append ONE PROJECTED message (the REPLAY path: a resumed session's
/// folded surface). It routes through the SAME writers the live round uses:
///   - an assistant row WITH calls -> the native assistant turn (role,
///     content, tool_calls) — byte-identical to the live writer's output;
///   - an assistant row WITHOUT calls -> the plain {role, content};
///   - a paired tool row -> the addressed {role:"tool", tool_call_id,
///     content};
///   - anything else (user / developer / an ORPHAN result, which the
///     projection guarded into role:"user") -> the plain {role, content}.
/// The parity between the live round and the replay is what this helper
/// buys: ONE writer, no drift.
inline void appendProjectedHistoryMessage(
    rapidjson::Value& messages, rapidjson::Value::AllocatorType& alloc,
    const ProjectedMessage& m) {
  if (m.role == "assistant" && !m.toolCalls.empty()) {
    appendAssistantHistoryMessage(messages, alloc, m.content, m.toolCalls);
    return;
  }
  if (m.role == "tool") {
    appendToolResultMessage(messages, alloc, m.toolCallId, m.content);
    return;
  }
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString(m.role, alloc), alloc);
  msg.AddMember("content", makeString(m.content, alloc), alloc);
  messages.PushBack(msg, alloc);
}

}  // namespace nexus

#endif  // NEXUS_HISTORY_MESSAGE_H

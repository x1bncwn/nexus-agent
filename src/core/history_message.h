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

/// The projected message's TEXT for the compaction estimator AND the
/// summarizer (2026-12-26 reasoning mirror, Task 5): the content plus the
/// REASONING plus the tool calls — the assistant's calls and thinking ARE
/// part of what the model said. The summarizer sees the thinking (claude-
/// code parity: durable decisions live there); the estimator counts it —
/// carriage is UNIVERSAL (the operator's 2026-12-26 ruling: a provider does
/// not reject its own emitted shape), so counting it is ACCURATE, not a
/// conservative hedge.
inline std::string messageText(const ProjectedMessage& m) {
  std::string text = m.content;
  if (!m.reasoning.empty()) text += "\n" + m.reasoning;
  if (!m.toolCalls.empty()) text += "\n" + toolCallsJson(m.toolCalls);
  return text;
}

/// Append the assistant turn: role + content + the native tool_calls array
/// (always present, empty for a prose-only turn). The caller's array and
/// allocator own the result; `calls` is only read.
inline void appendAssistantHistoryMessage(
    rapidjson::Value& messages, rapidjson::Value::AllocatorType& alloc,
    const std::string& content, const std::vector<ToolCall>& calls,
    const std::string& reasoning = "") {
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString("assistant", alloc), alloc);
  msg.AddMember("content", makeString(content, alloc), alloc);
  // THE REASONING CHANNEL (2026-12-26 reasoning mirror) — rides BETWEEN
  // content and tool_calls (the writers' order is pinned by the parity
  // test; carriage is UNIVERSAL — no per-provider gate).
  if (!reasoning.empty())
    msg.AddMember("reasoning_content", makeString(reasoning, alloc), alloc);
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
  // parts, tool_calls = the ToolCall parts in order, reasoning_content =
  // the Reasoning parts (UNIVERSAL carriage — the operator's 2026-12-26
  // ruling; no per-provider gate).
  //
  // THE ORPHAN RULE (Task 4): a reasoning-only turn — no Text, no ToolCall —
  // carries NO wire message (the Esc-cut case; claude-code's
  // filterOrphanedThinkingOnly parity). The LOG keeps the turn; the wire
  // drops it.
  if (!reply.hasToolCalls() && reply.text().empty() &&
      !reply.reasoning().empty())
    return;
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString("assistant", alloc), alloc);
  msg.AddMember("content", makeString(reply.text(), alloc), alloc);
  // THE REASONING CHANNEL — rides BETWEEN content and tool_calls (the order
  // is pinned by the parity test).
  if (!reply.reasoning().empty())
    msg.AddMember("reasoning_content", makeString(reply.reasoning(), alloc),
                  alloc);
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
    appendAssistantHistoryMessage(messages, alloc, m.content, m.toolCalls,
                                  m.reasoning);
    return;
  }
  if (m.role == "tool") {
    appendToolResultMessage(messages, alloc, m.toolCallId, m.content);
    return;
  }
  // THE ORPHAN RULE (Task 4): a reasoning-only assistant turn carries NO wire
  // message — the live writer's mirror. NOTE (the reviewer's I1): this is a
  // WRITER-LEVEL guard; the ENGINE never produces a reasoning-only turn today
  // (Esc-cut reasoning is display-only — the cancel path replaces the reply
  // before any log write; a completed reasoning-only turn fails acceptFinal),
  // so the guard is defense-in-depth, not a live "log keeps / wire drops" path.
  if (m.role == "assistant" && m.content.empty() && !m.reasoning.empty())
    return;
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString(m.role, alloc), alloc);
  msg.AddMember("content", makeString(m.content, alloc), alloc);
  // THE REASONING CHANNEL (Task 4) — the prose-only assistant turn's
  // reasoning (the live round's prose-only writer mirrors this order).
  if (m.role == "assistant" && !m.reasoning.empty())
    msg.AddMember("reasoning_content", makeString(m.reasoning, alloc), alloc);
  messages.PushBack(msg, alloc);
}

}  // namespace nexus

#endif  // NEXUS_HISTORY_MESSAGE_H

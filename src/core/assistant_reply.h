#ifndef NEXUS_ASSISTANT_REPLY_H
#define NEXUS_ASSISTANT_REPLY_H

/** @file assistant_reply.h
 * THE one assistant-message shape (2026-12-04 one-transport-shape plan).
 *
 * There are TWO carriers and ONE shape:
 *   - the NATIVE carrier: the server structures the reply — it arrives as
 *     a chat-completion `message` object with `content` + `tool_calls`;
 *   - the SCHEMA carrier: the MODEL writes the reply — the same message
 *     arrives as JSON text inside `message.content`, framed by a
 *     `response_format` that describes this exact shape.
 *
 * Both parse into the SAME typed `AssistantReply`, and everything after
 * the parse (execution, history, logging, UI) is identical. The manual
 * carrier is NOT a fallback dialect: it ships the same tools catalog and
 * produces the same native history, including `role:"tool"` results.
 *
 * Wire form (the only form — request history, log event, executor input):
 *   {"role":"assistant","content":"<prose>","tool_calls":[
 *     {"id":"call_1","type":"function",
 *      "function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]}
 * `arguments` is a JSON-ENCODED STRING on the wire (the OpenAI-native
 * form); an inline object is accepted as provider tolerance on parse.
 * The internal ToolCall is FLAT ({id,name,args}) — the flat form exists
 * only here, never on the wire.
 *
 * Header-only pure logic (the tool_call_parse.h / envelope_text.h
 * pattern) so tests/test_assistant_reply.cpp pins the contract without
 * linking the client. RapidJSON only.
 */

#include "core/json_repair.h"
#include "core/json_util.h"
#include "core/tool_call_parse.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <string>
#include <vector>

namespace nexus {

/// One tool invocation, flat and typed. `args` owns its tree (move-only).
struct ToolCall {
  std::string id;            ///< The provider/model's call id (may be empty).
  std::string name;          ///< The tool name (never empty on success).
  rapidjson::Document args;  ///< The arguments OBJECT (empty when omitted).
};

/// A whole assistant turn: the prose for the user plus the calls to run.
/// Move-only (a Document forbids copying) — every assignment moves.
struct AssistantReply {
  std::string content;            ///< The reply-channel prose (may be empty).
  std::vector<ToolCall> toolCalls;  ///< Zero or more calls, in model order.
};

/// Parse ONE nested wire entry {id,type,function:{name,arguments}} into the
/// flat ToolCall. A flat entry (no `function` object) is an ERROR — the
/// wire shape is nested, full stop. `arguments` may be a JSON-encoded
/// string or an inline object. Names/ids carrying JSON-structural or
/// control bytes are rejected via the shared nameOrIdIsCorrupted gate (the
/// poisoned-echo loop of 2026-10-16). Thread-safe: no shared state.
///
/// THE CALL-ID CONTRACT (the 2026-12-15 audit, P1): a MISSING, NULL or
/// EMPTY `id` is SYNTHESIZED as "call_<entryIndex>" — never shipped empty.
/// The id is the address every downstream writer uses: the live round's
/// role:"tool" result (llama_client), the logged toolCall block, the
/// replay projection's pairing guard (which rejects an empty id and would
/// downgrade the result to a user turn — a live/replay history DIVERGENCE
/// and a potential provider HTTP 400). `entryIndex` is the call's position
/// in the round's tool_calls array (the log writer emits one block per
/// call in order, so the projection's block counter aligns with it). A
/// non-string `id` stays an ERROR — synthesis repairs the shape, not the
/// type. A present non-empty id is kept verbatim.
inline bool parseNativeToolCallEntry(const rapidjson::Value& entry,
                                     std::size_t entryIndex, ToolCall& out,
                                     std::string& err) {
  if (!entry.IsObject()) {
    err = "tool call entry is not an object";
    return false;
  }
  if (!entry.HasMember("function") || !entry["function"].IsObject()) {
    err = "tool call entry is not the native nested shape "
          "(missing the 'function' object)";
    return false;
  }
  const rapidjson::Value& fn = entry["function"];
  if (!fn.HasMember("name") || !fn["name"].IsString() ||
      fn["name"].GetStringLength() == 0) {
    err = "missing/empty/non-string 'function.name'";
    return false;
  }
  if (entry.HasMember("id") && !entry["id"].IsNull() &&
      !entry["id"].IsString()) {
    err = "'id' must be a string";
    return false;
  }
  const std::string name(fn["name"].GetString(), fn["name"].GetStringLength());
  if (nameOrIdIsCorrupted(name)) {
    err = "'function.name' contains JSON-structural or control characters "
          "(corrupted emission — re-emit the whole tool_calls entry)";
    return false;
  }
  std::string id;
  if (entry.HasMember("id") && entry["id"].IsString()) {
    id.assign(entry["id"].GetString(), entry["id"].GetStringLength());
    if (nameOrIdIsCorrupted(id)) {
      err = "'id' contains JSON-structural or control characters "
            "(corrupted emission — re-emit the whole tool_calls entry)";
      return false;
    }
  }
  if (id.empty()) {
    // THE SYNTHESIS ✓ (the call-id contract above): the address must exist
    // at parse time — the live result, the log block and the replay
    // projection all derive from THIS field ✓. "call_<index>" mirrors the
    // providers' own convention (call_1, call_pane_ls — the [A-Za-z0-9_.:-]
    // shape nameOrIdIsCorrupted was built around ✓) and is stable across
    // re-parses (the index is the entry's position in the array ✓).
    id = "call_" + std::to_string(entryIndex);
  }

  out.args.SetObject();
  if (fn.HasMember("arguments") && !fn["arguments"].IsNull()) {
    const rapidjson::Value& a = fn["arguments"];
    if (a.IsString()) {
      const std::string text(a.GetString(), a.GetStringLength());
      if (!text.empty()) {
        // THE CONTROL-BYTE REPAIR ✓ (json_repair.h ✓): the arguments
        // string is a DOUBLE-encoded payload ✓ — the outer layer decoded
        // the model's `\n` ✓ into a RAW newline ✓, and strict JSON
        // forbids a raw control byte inside a string value ✓. The
        // repair re-escapes those bytes ✓ so the inner parse succeeds ✓
        // and the tool receives the model's ORIGINAL text ✓ (a real
        // newline ✓ — not a literal backslash-n ✓).
        //
        // A GENUINELY malformed payload ✓ (a missing value ✓, a stray
        // brace ✓) is STILL rejected ✓ — the repair only touches bytes
        // that are illegal inside a string VALUE ✓.
        const std::string repaired = escapeControlBytesInStrings(text);
        std::string parseErr;
        if (!parseJson(repaired, out.args, &parseErr)) {
          err = "'function.arguments' is not valid JSON: " + parseErr;
          return false;
        }
        if (!out.args.IsObject()) {
          err = "'function.arguments' must decode to a JSON object";
          return false;
        }
      }
    } else if (a.IsObject()) {
      out.args.CopyFrom(a, out.args.GetAllocator());
    } else {
      err = "'function.arguments' must be a JSON-encoded string or an object";
      return false;
    }
  }

  out.name = name;
  out.id = id;
  return true;
}

/// Parse the NATIVE carrier: a chat-completion body's `message` object.
/// `content` null/absent reads as empty prose; a missing `tool_calls`
/// reads as no calls. The error names the offending entry index.
///
/// ATOMIC: on failure the reply is left EMPTY (no prose, no calls) — the
/// executor must never see a half-parsed call list (a rejected entry
/// poisons the whole turn, not just that entry).
inline bool parseNativeMessage(const rapidjson::Value& message,
                               AssistantReply& out, std::string& err) {
  if (!message.IsObject()) {
    err = "assistant message is not a JSON object";
    out.content.clear();
    out.toolCalls.clear();
    return false;
  }
  out.content.clear();
  out.toolCalls.clear();
  if (message.HasMember("content") && message["content"].IsString())
    out.content.assign(message["content"].GetString(),
                       message["content"].GetStringLength());
  if (message.HasMember("tool_calls") && !message["tool_calls"].IsNull()) {
    if (!message["tool_calls"].IsArray()) {
      err = "'tool_calls' must be an array";
      out.content.clear();
      out.toolCalls.clear();
      return false;
    }
    // The calls are collected LOCALLY and moved into `out` only when the
    // WHOLE list parsed — a rejected entry leaves no calls behind.
    std::vector<ToolCall> calls;
    std::size_t index = 0;
    for (const auto& entry : message["tool_calls"].GetArray()) {
      ToolCall call;
      std::string entryErr;
      if (!parseNativeToolCallEntry(entry, index, call, entryErr)) {
        err = "tool_calls[" + std::to_string(index) + "]: " + entryErr;
        out.content.clear();
        out.toolCalls.clear();
        return false;
      }
      calls.push_back(std::move(call));
      ++index;
    }
    out.toolCalls = std::move(calls);
  }
  return true;
}

/// Parse the SCHEMA carrier: the JSON text the model wrote. The typed gate
/// (a JSON OBJECT or failure) applies first, then the shape's own strict
/// contract: a string `content` and a `tool_calls` array are BOTH required
/// (a tool-only reply carries "content":"", a prose-only reply carries
/// "tool_calls":[]). The old private envelope ({"messages":[…],…}) fails
/// here on purpose. An empty content AND empty tool_calls is a VALID parse
/// — the caller decides what a degenerate turn means.
inline bool parseSchemaMessage(const std::string& text, AssistantReply& out,
                               std::string& err) {
  rapidjson::Document doc;
  if (!parseJsonObject(text, doc, &err)) return false;
  if (!doc.HasMember("content") || !doc["content"].IsString()) {
    err = "schema reply must carry a string 'content' "
          "(the native assistant message, not a private envelope)";
    return false;
  }
  if (!doc.HasMember("tool_calls") || !doc["tool_calls"].IsArray()) {
    err = "schema reply must carry a 'tool_calls' array "
          "(empty when the reply is prose only)";
    return false;
  }
  return parseNativeMessage(doc, out, err);
}

/// Serialize the typed reply to the native assistant-message JSON (compact).
/// Every call writes {id,type:"function",function:{name,arguments}} with
/// `arguments` as a STRING — an EMPTY args object ships as "{}" and NEVER as
/// the empty string (`arguments` must be a JSON-encoded OBJECT; NVIDIA's
/// request validator rejects `arguments: ""` with HTTP 400). The
/// `tool_calls` array is always present, even when empty.
inline std::string writeAssistantMessage(const AssistantReply& reply) {
  rapidjson::Document doc;
  doc.SetObject();
  auto& alloc = doc.GetAllocator();
  doc.AddMember("role", makeString("assistant", alloc), alloc);
  doc.AddMember("content", makeString(reply.content, alloc), alloc);
  rapidjson::Value calls(rapidjson::kArrayType);
  for (const auto& call : reply.toolCalls) {
    rapidjson::Value entry(rapidjson::kObjectType);
    entry.AddMember("id", makeString(call.id, alloc), alloc);
    entry.AddMember("type", makeString("function", alloc), alloc);
    rapidjson::Value fn(rapidjson::kObjectType);
    fn.AddMember("name", makeString(call.name, alloc), alloc);
    const std::string args =
        (call.args.IsObject() && !call.args.ObjectEmpty())
            ? serializeJson(call.args)
            : std::string("{}");
    fn.AddMember("arguments", makeString(args, alloc), alloc);
    entry.AddMember("function", fn, alloc);
    calls.PushBack(entry, alloc);
  }
  doc.AddMember("tool_calls", calls, alloc);
  return serializeJson(doc);
}

/// The native assistant-message JSON Schema (spec §6.2, verbatim) — the
/// schema carrier's `response_format` payload. `required` appears at EVERY
/// object level (OpenAI strict mode demands it). Parsed once; the returned
/// reference lives for the process's duration (function-local static).
inline const rapidjson::Value& assistantMessageSchema() {
  static const rapidjson::Document schema = [] {
    rapidjson::Document d;
    d.Parse(R"JSON(
{ "type": "object", "additionalProperties": false,
  "properties": {
    "content":     { "type": "string" },
    "tool_calls":  { "type": "array", "items": {
      "type": "object", "additionalProperties": false,
      "properties": {
        "id":       { "type": "string" },
        "type":     { "type": "string", "enum": ["function"] },
        "function": { "type": "object", "additionalProperties": false,
          "properties": {
            "name":      { "type": "string" },
            "arguments": { "type": "string" } },
          "required": ["name", "arguments"] } },
      "required": ["id", "type", "function"] } } },
  "required": ["content", "tool_calls"] }
)JSON");
    return d;
  }();
  return schema;
}

}  // namespace nexus

#endif  // NEXUS_ASSISTANT_REPLY_H

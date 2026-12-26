#ifndef NEXUS_SSE_STATE_H
#define NEXUS_SSE_STATE_H

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "build_request_body.h"
#include "core/cpu_probe.hpp"
#include "core/json_util.h"
#include "core/logger.hpp"
#include "sse_adapter.h"
#include "stall_clock.h"

namespace nexus {

/// The folded state of ONE streaming attempt.
///
/// The curl write callback folds every SSE event into this state as it
/// arrives, so the UI sees reasoning + content live; afterwards the
/// transport synthesizes the non-streaming-shaped chat-completion body from
/// the accumulated state — the engine's parse path is byte-identical
/// between streaming and non-streaming calls.
///
/// The live sinks are borrowed pointers into the caller's snapshot (the
/// request's StreamSink), never copies: the callback must not copy a
/// std::function per delta. A null pointer means "no hook" — the same
/// condition the old sink check expressed.
struct SseState {
  std::unique_ptr<SseAdapter> adapter;
  const std::function<void(const std::string&)>* onText = nullptr;
  const std::function<void(const std::string&)>* onReasoning = nullptr;
  std::string content;      // folded delta.content (envelope JSON under schema)
  std::string reasoning;    // folded delta.reasoning_content / delta.reasoning
  rapidjson::Document toolCalls;  // reassembled native message.tool_calls
  rapidjson::Document usage;      // usage object from the final chunk, if any
  bool gotDone = false;
  bool hardFail = false;
  std::string finishReason;  // folded from the terminal chunk ("length" = clipped)
  // Per-request appdata stall clock: armed at attempt build, touched on every
  // byte off the wire. The state is per-STREAM (not per-process) so a
  // child's stream can never disarm the parent's watch.
  nexus::StallClock stall;
  // The first bytes off the wire, verbatim (bounded). The SSE callback owns
  // the bytes on a streaming attempt, so the response body stays EMPTY — a
  // 4xx error body (the server's own explanation of the rejection) was
  // therefore LOST and the diagnostic printed "(empty)". This head keeps
  // that explanation available for the error path.
  std::string rawHead;

  void resetForAttempt(const std::string& adapterName) {
    adapter = makeAdapter(adapterName);
    content.clear();
    reasoning.clear();
    toolCalls.SetNull();
    usage.SetNull();
    gotDone = false;
    hardFail = false;
    finishReason.clear();
    rawHead.clear();
  }
};

/// Fold one adapter event into the accumulating state + fire the live sink.
inline void foldSseEvent(SseState& s, const SseEvent& e) {
  using K = SseEvent::Kind;
  switch (e.kind) {
    case K::content_delta:
      s.content += e.content;
      if (s.onText && *s.onText) {
        // THE DELTA HAND-OFF (the probe's breakdown, 2026-12-03): the
        // sink call — the WORKER's side of the UI backflow ✓ (the agent's
        // stream sink → the event sink → the feed append → the posted
        // paint ✓). It runs per DELTA, so it is the one worker cost that
        // scales with the number of chunks, not just their bytes ✓.
        cpu_probe::ScopeProbe probeDelta("delta_handoff");
        (*s.onText)(e.content);
      }
      break;
    case K::reasoning_delta:
      // Observability: log the FIRST delta of each stream (sink state + byte
      // count), never the rest — arrival is a one-shot question.
      if (s.reasoning.empty()) {
        Logger::log("[sse] first reasoning delta handed to sink (len=" +
                        std::to_string(e.content.size()) + " sink=" +
                        (s.onReasoning ? (s.onReasoning && *s.onReasoning ? "live" : "null-cb")
                                       : "null") +
                        ")",
                    Logger::DEBUG, "llama_client");
      }
      s.reasoning += e.content;
      if (s.onReasoning && *s.onReasoning) {
        cpu_probe::ScopeProbe probeDelta("delta_handoff");
        (*s.onReasoning)(e.content);
      }
      break;

    case K::tool_call_delta: {
      // Reassemble fragments per tool index: first fragment of a call carries
      // id + name; later fragments carry only an arguments continuation.
      if (!s.toolCalls.IsArray()) s.toolCalls.SetArray();
      auto& alloc = s.toolCalls.GetAllocator();
      const int idx = e.toolIndex;
      while (static_cast<int>(s.toolCalls.Size()) <= idx) {
        rapidjson::Value tce(rapidjson::kObjectType);
        tce.AddMember("id", makeString("", alloc), alloc);
        tce.AddMember("type", makeString("function", alloc), alloc);
        rapidjson::Value fn(rapidjson::kObjectType);
        fn.AddMember("name", makeString("", alloc), alloc);
        fn.AddMember("arguments", makeString("", alloc), alloc);
        tce.AddMember("function", fn, alloc);
        s.toolCalls.PushBack(tce, alloc);
      }
      rapidjson::Value& tc = s.toolCalls[idx];
      if (!e.toolId.empty())
        tc["id"].SetString(e.toolId.c_str(),
                           static_cast<rapidjson::SizeType>(e.toolId.size()),
                           alloc);
      rapidjson::Value& fn = tc["function"];
      if (!e.toolName.empty())
        fn["name"].SetString(
            e.toolName.c_str(),
            static_cast<rapidjson::SizeType>(e.toolName.size()), alloc);
      rapidjson::Value& argsV = fn["arguments"];
      const std::string joined(
          argsV.GetString(),
          argsV.GetStringLength());
      const std::string appended = joined + e.content;
      argsV.SetString(appended.c_str(),
                      static_cast<rapidjson::SizeType>(appended.size()), alloc);
      break;
    }
    case K::done:
      s.gotDone = true;
      if (!e.finishReason.empty()) s.finishReason = e.finishReason;
      if (!e.usage.IsNull())
        s.usage.CopyFrom(e.usage, s.usage.GetAllocator());
      break;
    case K::error:
      s.hardFail = true;
      break;
  }
}

/// Synthesize a non-streaming-shaped chat-completion body from the folded SSE
/// state so the engine's parse path is reused verbatim.
///
/// NOTE on reasoning_content (2026-12-26 reasoning mirror, Task 2): the
/// folded reasoning RIDES the synthesized body — the parse path assembles
/// the Reasoning part (the parts union's live-round assembly), so a streamed
/// round and a non-streaming one parse identically. The old double-publish
/// concern is RESOLVED by design: the folded reasoning rides the REPLY (the
/// parse assembles the Reasoning part); the UI gets reasoning live from the
/// sink (delta by delta), and the wire carriage is universal — there is no
/// second publish of the same reasoning to the UI.
inline std::string synthesizeNonStreamingBody(const SseState& s) {
  rapidjson::Document root;
  root.SetObject();
  auto& alloc = root.GetAllocator();
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", makeString("assistant", alloc), alloc);
  msg.AddMember("content", makeString(s.content, alloc), alloc);  // envelope JSON (or plain prose)
  // THE REASONING CHANNEL ✓ — an empty reasoning adds NO member (the parse
  // drops an empty part anyway; the member's absence keeps the wire-shape
  // of a reasoning-free stream byte-identical to the pre-Task-2 shape).
  if (!s.reasoning.empty())
    msg.AddMember("reasoning_content", makeString(s.reasoning, alloc),
                  alloc);
  if (s.toolCalls.IsArray()) {
    rapidjson::Value calls;
    calls.CopyFrom(s.toolCalls, alloc);
    msg.AddMember("tool_calls", calls, alloc);
  }
  rapidjson::Value choice(rapidjson::kObjectType);
  choice.AddMember("message", msg, alloc);
  choice.AddMember("index", makeInt(0), alloc);
  if (!s.finishReason.empty())
    choice.AddMember("finish_reason", makeString(s.finishReason, alloc), alloc);
  rapidjson::Value choices(rapidjson::kArrayType);
  choices.PushBack(choice, alloc);
  root.AddMember("choices", choices, alloc);
  if (!s.usage.IsNull()) {
    rapidjson::Value usage;
    usage.CopyFrom(s.usage, alloc);
    root.AddMember("usage", usage, alloc);
  }
  return nexus::serializeRequestBody(root);
}

/// The verdict after a streaming attempt is flushed.
struct SseFinish {
  bool hardFail = false;       // the adapter hit a parse error
  bool adapterAccepts = false; // the adapter says the response is SSE-shaped
  bool gotDone = false;        // the stream carried its terminal frame
  std::string body;            // the synthesized non-streaming-shaped body
};

/// Flush the adapter's trailing frame, fold it into `s`, and report whether
/// the folded state is usable as the attempt's body.
///
/// `contentType` is the response's Content-Type (the adapter decides
/// whether the response was SSE at all). `body` is filled unconditionally —
/// the caller decides whether to use it.
inline SseFinish finishSseAttempt(SseState& s, const std::string& contentType) {
  SseFinish f;
  if (s.adapter) {
    // Flush the adapter's trailing partial frame (some servers end without
    // a final newline / [DONE]).
    for (const auto& e : s.adapter->finish()) foldSseEvent(s, e);
    f.adapterAccepts = s.adapter->accepts(200, contentType);
  }
  f.hardFail = s.hardFail;
  f.gotDone = s.gotDone;
  f.body = synthesizeNonStreamingBody(s);
  return f;
}

}  // namespace nexus

#endif  // NEXUS_SSE_STATE_H

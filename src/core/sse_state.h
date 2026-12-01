#ifndef NEXUS_SSE_STATE_H
#define NEXUS_SSE_STATE_H

#include <json/json.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "build_request_body.h"
#include "core/logger.hpp"
#include "sse_adapter.h"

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
  Json::Value toolCalls;    // reassembled native message.tool_calls
  Json::Value usage;        // usage object from the final chunk, if any
  bool gotDone = false;
  bool hardFail = false;
  std::string finishReason;  // folded from the terminal chunk ("length" = clipped)
  // Per-request appdata stall clock: armed at attempt build, touched on every
  // byte off the wire. The state is per-STREAM (not per-process) so a
  // child's stream can never disarm the parent's watch.
  std::chrono::steady_clock::time_point armedAt{};
  std::chrono::steady_clock::time_point lastTouch{};
  // Silent-stream budget, ms — armed from Provider::stallTimeoutS at attempt
  // build. BOTH zombie guards read it: curl LOW_SPEED_TIME is set to the same
  // seconds, and the appdata deadline helper counts down against this.
  long long stallBudgetMs = 60000;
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
    toolCalls = Json::Value(Json::nullValue);
    usage = Json::Value(Json::nullValue);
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
      if (s.onText && *s.onText) (*s.onText)(e.content);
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
      if (s.onReasoning && *s.onReasoning) (*s.onReasoning)(e.content);
      break;

    case K::tool_call_delta: {
      // Reassemble fragments per tool index: first fragment of a call carries
      // id + name; later fragments carry only an arguments continuation.
      if (!s.toolCalls.isArray()) s.toolCalls = Json::Value(Json::arrayValue);
      int idx = e.toolIndex;
      while ((int)s.toolCalls.size() <= idx) {
        Json::Value tce;
        tce["id"] = "";
        tce["type"] = "function";
        tce["function"]["name"] = "";
        tce["function"]["arguments"] = "";
        s.toolCalls.append(tce);
      }
      Json::Value& tc = s.toolCalls[idx];
      if (!e.toolId.empty()) tc["id"] = e.toolId;
      if (!e.toolName.empty()) tc["function"]["name"] = e.toolName;
      tc["function"]["arguments"] =
          tc["function"]["arguments"].asString() + e.content;
      break;
    }
    case K::done:
      s.gotDone = true;
      if (!e.finishReason.empty()) s.finishReason = e.finishReason;
      if (!e.usage.isNull()) s.usage = e.usage;
      break;
    case K::error:
      s.hardFail = true;
      break;
  }
}

/// Synthesize a non-streaming-shaped chat-completion body from the folded SSE
/// state so the engine's parse path is reused verbatim.
///
/// NOTE on reasoning_content: streaming already hand-carried those deltas to
/// the UI via the reasoning sink, so they are NOT re-emitted into the
/// synthesized body (that would double-publish). If reasoning_content shows
/// up in the parse path, it came from a REAL non-streaming request (the
/// stream-failure fallback) and the UI should surface it.
inline std::string synthesizeNonStreamingBody(const SseState& s) {
  Json::Value msg;
  msg["role"] = "assistant";
  msg["content"] = s.content;                    // envelope JSON (or plain prose)
  if (s.toolCalls.isArray()) msg["tool_calls"] = s.toolCalls;
  Json::Value choice;
  choice["message"] = msg;
  choice["index"] = 0;
  if (!s.finishReason.empty()) choice["finish_reason"] = s.finishReason;
  Json::Value root;
  root["choices"] = Json::Value(Json::arrayValue);
  root["choices"].append(choice);
  if (!s.usage.isNull()) root["usage"] = s.usage;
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

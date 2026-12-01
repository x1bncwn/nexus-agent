/**
 * Unit tests for src/core/sse_state.h — the SSE fold and the stream
 * finalizer.
 *
 * The fold is where a streaming attempt becomes a body the engine can
 * parse: deltas accumulate, native tool-call fragments reassemble per
 * index, and the finalizer flushes the adapter's trailing frame and asks
 * the adapter whether the response was SSE at all. Both the sync path and
 * the async path go through it, so its contract is pinned here.
 */
#include "core/sse_state.h"

#include <json/json.h>

#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

/// Content and reasoning deltas accumulate AND reach the live sink.
void test_fold_content_and_reasoning() {
  nexus::SseState s;
  std::string text;
  std::string reasoning;
  std::function<void(const std::string&)> onText =
      [&](const std::string& v) { text += v; };
  std::function<void(const std::string&)> onReasoning =
      [&](const std::string& v) { reasoning += v; };
  s.onText = &onText;
  s.onReasoning = &onReasoning;

  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::content_delta;
  e.content = "hel";
  nexus::foldSseEvent(s, e);
  e.kind = nexus::SseEvent::Kind::content_delta;
  e.content = "lo";
  nexus::foldSseEvent(s, e);
  e.kind = nexus::SseEvent::Kind::reasoning_delta;
  e.content = "think";
  nexus::foldSseEvent(s, e);

  CHECK(s.content == "hello");
  CHECK(s.reasoning == "think");
  CHECK(text == "hello");
  CHECK(reasoning == "think");
}

/// An empty callback is NOT called (the engine's sink may carry only one
/// of the two hooks).
void test_fold_without_sink() {
  nexus::SseState s;
  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::content_delta;
  e.content = "x";
  nexus::foldSseEvent(s, e);
  CHECK(s.content == "x");
}

/// Native tool-call fragments reassemble per index: the first fragment
/// carries the id + name, later fragments continue the arguments string.
void test_fold_tool_calls_reassemble() {
  nexus::SseState s;

  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::tool_call_delta;
  e.toolIndex = 0;
  e.toolId = "call_1";
  e.toolName = "shell";
  e.content = "{\"cmd\":";
  nexus::foldSseEvent(s, e);

  e.kind = nexus::SseEvent::Kind::tool_call_delta;
  e.toolIndex = 0;
  e.toolId.clear();
  e.toolName.clear();
  e.content = "\"ls\"}";
  nexus::foldSseEvent(s, e);

  // A second call at another index must not disturb the first.
  e.kind = nexus::SseEvent::Kind::tool_call_delta;
  e.toolIndex = 1;
  e.toolId = "call_2";
  e.toolName = "read_file";
  e.content = "{}";
  nexus::foldSseEvent(s, e);

  CHECK(s.toolCalls.isArray());
  CHECK(s.toolCalls.size() == 2);
  CHECK(s.toolCalls[0]["id"].asString() == "call_1");
  CHECK(s.toolCalls[0]["function"]["name"].asString() == "shell");
  CHECK(s.toolCalls[0]["function"]["arguments"].asString() == "{\"cmd\":\"ls\"}");
  CHECK(s.toolCalls[1]["id"].asString() == "call_2");
  CHECK(s.toolCalls[1]["function"]["name"].asString() == "read_file");
  CHECK(s.toolCalls[1]["function"]["arguments"].asString() == "{}");
}

/// The terminal frame carries the finish reason and the usage.
void test_fold_done() {
  nexus::SseState s;
  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::done;
  e.finishReason = "length";
  e.usage["total_tokens"] = 42;
  nexus::foldSseEvent(s, e);
  CHECK(s.gotDone);
  CHECK(s.finishReason == "length");
  CHECK(s.usage["total_tokens"].asInt() == 42);
}

/// A hard error marks the attempt unusable.
void test_fold_error() {
  nexus::SseState s;
  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::error;
  nexus::foldSseEvent(s, e);
  CHECK(s.hardFail);
}

/// The synthesized body is the chat-completion shape the engine parses.
void test_synthesize_body() {
  nexus::SseState s;
  s.content = "the answer";
  s.finishReason = "stop";
  s.usage["total_tokens"] = 7;

  const std::string body = nexus::synthesizeNonStreamingBody(s);
  Json::Value v;
  std::istringstream is(body);
  std::string errs;
  CHECK(Json::parseFromStream(Json::CharReaderBuilder(), is, &v, &errs));
  CHECK(v["choices"].isArray());
  CHECK(v["choices"].size() == 1);
  CHECK(v["choices"][0]["message"]["role"].asString() == "assistant");
  CHECK(v["choices"][0]["message"]["content"].asString() == "the answer");
  CHECK(v["choices"][0]["finish_reason"].asString() == "stop");
  CHECK(v["usage"]["total_tokens"].asInt() == 7);
}

/// The finalizer flushes the adapter's trailing partial frame — a server
/// that ends without a newline still delivers its last delta.
void test_finish_flushes_trailing_frame() {
  nexus::SseState s;
  s.adapter = nexus::makeAdapter("openai");
  const std::string frame =
      R"({"choices":[{"delta":{"content":"tail"}}]})";
  std::vector<nexus::SseEvent> events;
  // No trailing newline: feed() keeps it buffered, finish() flushes it.
  CHECK(s.adapter->feed(("data: " + frame).c_str(), frame.size() + 6, events));
  CHECK(events.empty());
  CHECK(s.content.empty());

  const nexus::SseFinish f = nexus::finishSseAttempt(s, "text/event-stream");
  CHECK(f.adapterAccepts);
  CHECK(!f.hardFail);
  CHECK(s.content == "tail");
  CHECK(f.body.find("tail") != std::string::npos);
}

/// A response the adapter does not recognize as SSE is not usable — the
/// caller falls back to a plain attempt.
void test_finish_rejects_non_sse() {
  nexus::SseState s;
  s.adapter = nexus::makeAdapter("openai");
  const nexus::SseFinish f = nexus::finishSseAttempt(s, "application/json");
  CHECK(!f.adapterAccepts);
}

}  // namespace

int main() {
  test_fold_content_and_reasoning();
  test_fold_without_sink();
  test_fold_tool_calls_reassemble();
  test_fold_done();
  test_fold_error();
  test_synthesize_body();
  test_finish_flushes_trailing_frame();
  test_finish_rejects_non_sse();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_sse_state\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_sse_state (8 suites)\n");
  return 0;
}

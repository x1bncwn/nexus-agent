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

#include "core/assistant_reply.h"
#include "core/json_util.h"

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

  CHECK(s.toolCalls.IsArray());
  CHECK(s.toolCalls.Size() == 2);
  CHECK(nexus::getString(s.toolCalls[0], "id") == "call_1");
  CHECK(nexus::getString(s.toolCalls[0]["function"], "name") == "shell");
  CHECK(nexus::getString(s.toolCalls[0]["function"], "arguments") ==
        "{\"cmd\":\"ls\"}");
  CHECK(nexus::getString(s.toolCalls[1], "id") == "call_2");
  CHECK(nexus::getString(s.toolCalls[1]["function"], "name") == "read_file");
  CHECK(nexus::getString(s.toolCalls[1]["function"], "arguments") == "{}");
}

/// The terminal frame carries the finish reason and the usage.
void test_fold_done() {
  nexus::SseState s;
  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::done;
  e.finishReason = "length";
  e.usage.SetObject();
  e.usage.AddMember("total_tokens", nexus::makeInt(42),
                    e.usage.GetAllocator());
  nexus::foldSseEvent(s, e);
  CHECK(s.gotDone);
  CHECK(s.finishReason == "length");
  CHECK(s.usage["total_tokens"].GetInt() == 42);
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
  s.usage.SetObject();
  s.usage.AddMember("total_tokens", nexus::makeInt(7),
                    s.usage.GetAllocator());

  const std::string body = nexus::synthesizeNonStreamingBody(s);
  rapidjson::Document v;
  CHECK(nexus::parseJson(body, v));
  CHECK(v["choices"].IsArray());
  CHECK(v["choices"].Size() == 1);
  CHECK(nexus::getString(v["choices"][0]["message"], "role") == "assistant");
  CHECK(nexus::getString(v["choices"][0]["message"], "content") ==
        "the answer");
  CHECK(nexus::getString(v["choices"][0], "finish_reason") == "stop");
  CHECK(v["usage"]["total_tokens"].GetInt() == 7);
}

/// Task 2 (the reasoning mirror, 2026-12-26): the synthesized body CARRIES
/// the folded reasoning — the parse path assembles the Reasoning part (the
/// parts union's live-round assembly). The sink contract is unchanged: the
/// reasoning still reaches the UI live, delta by delta.
void test_synthesize_carries_reasoning_into_parts() {
  nexus::SseState s;
  std::string reasoning;
  std::function<void(const std::string&)> onReasoning =
      [&](const std::string& v) { reasoning += v; };
  s.onReasoning = &onReasoning;

  nexus::SseEvent e;
  e.kind = nexus::SseEvent::Kind::reasoning_delta;
  e.content = "Let me think. ";
  nexus::foldSseEvent(s, e);
  e.content = "Done thinking.";
  nexus::foldSseEvent(s, e);
  e.kind = nexus::SseEvent::Kind::content_delta;
  e.content = "Here is the answer.";
  nexus::foldSseEvent(s, e);
  e.kind = nexus::SseEvent::Kind::tool_call_delta;
  e.toolIndex = 0;
  e.toolId = "call_1";
  e.toolName = "shell";
  e.content = "{\"cmd\":";
  nexus::foldSseEvent(s, e);
  e.toolId.clear();
  e.toolName.clear();
  e.content = "\"ls\"}";
  nexus::foldSseEvent(s, e);

  // THE SINK STILL FIRED — the UI's live contract is unchanged.
  CHECK(reasoning == "Let me think. Done thinking.");

  const std::string body = nexus::synthesizeNonStreamingBody(s);
  rapidjson::Document v;
  CHECK(nexus::parseJson(body, v));
  CHECK(v["choices"].IsArray());
  CHECK(v["choices"].Size() == 1);
  const rapidjson::Value& msg = v["choices"][0]["message"];

  // The parse path assembles the ORDERED parts — reasoning first.
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseNativeMessage(msg, reply, err));
  CHECK(reply.parts.size() == 3);
  if (reply.parts.size() == 3) {
    CHECK(reply.parts[0].kind == nexus::AssistantPartKind::Reasoning);
    CHECK(reply.parts[0].text == "Let me think. Done thinking.");
    CHECK(reply.parts[1].kind == nexus::AssistantPartKind::Text);
    CHECK(reply.parts[1].text == "Here is the answer.");
    CHECK(reply.parts[2].kind == nexus::AssistantPartKind::ToolCall);
    CHECK(reply.parts[2].call.name == "shell");
  }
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
  // STRUCTURAL ✓ (the operator's absolute rule): the synthesized body is
  // JSON — PARSE it, read the content MEMBER, compare by exact value ✓.
  rapidjson::Document bd;
  CHECK(bd.Parse(f.body.c_str()).HasParseError() == false);
  if (!bd.HasParseError()) {
    CHECK(bd.HasMember("choices") && bd["choices"].IsArray() &&
          bd["choices"].Size() == 1u);
    if (bd.HasMember("choices") && bd["choices"].IsArray() &&
        bd["choices"].Size() == 1u) {
      const rapidjson::Value& choice = bd["choices"][0];
      CHECK(choice.HasMember("message") && choice["message"].IsObject());
      if (choice.HasMember("message") && choice["message"].IsObject()) {
        const rapidjson::Value& msg = choice["message"];
        CHECK(msg.HasMember("content") && msg["content"].IsString());
        if (msg.HasMember("content") && msg["content"].IsString())
          CHECK(std::string(msg["content"].GetString(),
                            msg["content"].GetStringLength()) ==
                std::string("tail"));
      }
    }
  }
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
  test_synthesize_carries_reasoning_into_parts();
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

// Unit tests for src/core/sse_adapter.{h,cpp} — the per-provider SSE parsers.
// Exercises the byte→SseEvent transform against canned fixtures: content /
// reasoning deltas (both reasoning shapes), native tool_call fragments,
// partial frames across feed() calls, CRLF normalization, [DONE], usage,
// finish() tail-flush, and the anthropic stub's fallback signal. Mirrors the
// house discipline: g_failures counter, no framework, main returns nonzero.
#include "sse_adapter.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    auto _a = (a);                                                             \
    auto _b = (b);                                                             \
    if (!(_a == _b)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a,   \
                   #b);                                                        \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

namespace {

void feedAll(nexus::SseAdapter& a, const std::string& bytes,
             std::vector<nexus::SseEvent>& out) {
  a.feed(bytes.data(), bytes.size(), out);
}

// ---- openai baseline -------------------------------------------------------

void test_accepts_200_event_stream() {
  auto a = nexus::makeAdapter("openai");
  CHECK(a->accepts(200, "text/event-stream"));
  CHECK(a->accepts(200, "application/x-ndjson"));
  CHECK(a->accepts(200, ""));  // missing header tolerated
  CHECK(!a->accepts(415, "text/event-stream"));
}

void test_content_delta() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::content_delta);
  CHECK_EQ(out[0].content, std::string("hello"));
}

void test_reasoning_content_branch() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"thinking...\"}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::reasoning_delta);
  CHECK_EQ(out[0].content, std::string("thinking..."));
}

void test_reasoning_alt_branch() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"reasoning\":\"alt path\"}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::reasoning_delta);
  CHECK_EQ(out[0].content, std::string("alt path"));
}

void test_done_sentinel() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: [DONE]\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::done);
}

void test_tool_call_fragment_carries_index_id_name_args() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"shell\",\"arguments\":\"{\\\"bin\\\"\"}}]}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::tool_call_delta);
  CHECK_EQ(out[0].toolIndex, 0);
  CHECK_EQ(out[0].toolId, std::string("call_1"));
  CHECK_EQ(out[0].toolName, std::string("shell"));
  CHECK_EQ(out[0].content, std::string("{\"bin\""));
}

void test_partial_frame_buffers_across_feed_calls() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"conten", out);
  CHECK_EQ(out.size(), 0u);
  feedAll(*a, "t\":\"world\"}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK_EQ(out[0].content, std::string("world"));
}

void test_crlf_frames_normalized() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"content\":\"x\"}}]}\r\n\r\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::content_delta);
}

void test_usage_chunk_captured() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":3}}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::done);
  CHECK(out[0].usage.IsObject());
  CHECK_EQ(out[0].usage["prompt_tokens"].GetInt(), 12);
}

void test_finish_flushes_trailing_partial_frame() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"content\":\"tail\"}}]}", out);  // no newline
  CHECK_EQ(out.size(), 0u);
  auto tail = a->finish();
  bool found = false;
  for (const auto& e : tail) {
    if (e.kind == nexus::SseEvent::Kind::content_delta && e.content == "tail")
      found = true;
  }
  CHECK(found);
}

void test_non_data_lines_ignored() {
  auto a = nexus::makeAdapter("openai");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, ": keepalive\n\nevent: delta\n\nid: 3\n\n", out);
  CHECK_EQ(out.size(), 0u);
}

// ---- nim (forwards to openai today; separate surface for future drift) -----

void test_nim_reasoning_via_delta_reasoning() {
  auto a = nexus::makeAdapter("nim");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"reasoning\":\"step 1\"}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::reasoning_delta);
  CHECK_EQ(out[0].content, std::string("step 1"));
}

void test_nim_content_and_done() {
  auto a = nexus::makeAdapter("nim");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"content\":\"r\"}}]}\n\ndata: [DONE]\n\n", out);
  CHECK_EQ(out.size(), 2u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::content_delta);
  CHECK(out[1].kind == nexus::SseEvent::Kind::done);
}

// ---- anthropic stub ---------------------------------------------------------

void test_anthropic_stub_forces_fallback() {
  auto a = nexus::makeAdapter("anthropic");
  CHECK(!a->accepts(200, "text/event-stream"));
  std::vector<nexus::SseEvent> out;
  CHECK(!a->feed("data: x\n\n", 10, out));  // hard parse fail → transport falls back
  CHECK(a->finish().empty());
}

// ---- factory fallback -------------------------------------------------------

void test_unknown_name_falls_back_to_openai() {
  auto a = nexus::makeAdapter("some-future-provider");
  std::vector<nexus::SseEvent> out;
  feedAll(*a, "data: {\"choices\":[{\"delta\":{\"content\":\"z\"}}]}\n\n", out);
  CHECK_EQ(out.size(), 1u);
  CHECK(out[0].kind == nexus::SseEvent::Kind::content_delta);
}

}  // namespace

int main() {
  test_accepts_200_event_stream();
  test_content_delta();
  test_reasoning_content_branch();
  test_reasoning_alt_branch();
  test_done_sentinel();
  test_tool_call_fragment_carries_index_id_name_args();
  test_partial_frame_buffers_across_feed_calls();
  test_crlf_frames_normalized();
  test_usage_chunk_captured();
  test_finish_flushes_trailing_partial_frame();
  test_non_data_lines_ignored();
  test_nim_reasoning_via_delta_reasoning();
  test_nim_content_and_done();
  test_anthropic_stub_forces_fallback();
  test_unknown_name_falls_back_to_openai();

  if (g_failures == 0) {
    std::printf("PASS: test_sse_adapter (15 cases)\n");
    return 0;
  }
  std::fprintf(stderr, "FAILED: %d assertion(s) in test_sse_adapter\n", g_failures);
  return 1;
}

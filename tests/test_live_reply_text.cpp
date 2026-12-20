// Unit tests for src/tui/live_reply_text.h — the live reply row's text.
//
// ONE shape, TWO carriers (2026-12-04, the transport unification):
//   - the NATIVE carrier: the content deltas ARE the prose;
//   - the SCHEMA carrier: the content deltas are the native assistant
//     message JSON -> the `content` member's VALUE.
//
// The one-character rule: a stream that opens with '{' is JSON, not prose.
#include "tui/live_reply_text.h"

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

/// The NATIVE carrier: the deltas are the prose.
void test_native_prose_is_the_reply() {
  CHECK(nexus::tui::liveReplyText("Here is the answer.") ==
        "Here is the answer.");
  CHECK(nexus::tui::liveReplyText("line one\nline two") ==
        "line one\nline two");
  // The prose grows delta by delta: every prefix is the text so far.
  CHECK(nexus::tui::liveReplyText("Here") == "Here");
  CHECK(nexus::tui::liveReplyText("Here is") == "Here is");
  // The leading whitespace is not part of the reply.
  CHECK(nexus::tui::liveReplyText("\n  indented prose") == "\n  indented prose");
}

/// The SCHEMA carrier: the JSON's `content` member, never the JSON.
void test_schema_message_content_is_extracted() {
  // The spaced form (json.dumps' default separator).
  CHECK(nexus::tui::liveReplyText(
            "{\"content\": \"the answer\", \"tool_calls\": []}") ==
        "the answer");
  // The tight form (a model writing JSON by hand).
  CHECK(nexus::tui::liveReplyText(
            "{\"content\":\"the answer\",\"tool_calls\":[]}") == "the answer");
  // The tool-call round: an empty content, the calls in the array.
  CHECK(nexus::tui::liveReplyText(
            "{\"content\": \"\", \"tool_calls\": [{\"id\": \"call_1\", "
            "\"type\": \"function\", \"function\": {\"name\": \"shell\", "
            "\"arguments\": \"{\\\"cmd\\\":\\\"ls\\\"}\"}}]}") == "");
  // The escapes are decoded.
  CHECK(nexus::tui::liveReplyText(
            "{\"content\": \"line one\\nline two\\tand \\\"quoted\\\"\"}") ==
        "line one\nline two\tand \"quoted\"");
}

/// The leaks and the partials: nothing paints as the user's answer.
void test_leaks_and_partials_yield_nothing() {
  // A leaked tool call (the native carrier's brace-rooted habit).
  CHECK(nexus::tui::liveReplyText(
            "{\"messages\":[],\"tool_calls\":[{\"id\":\"call_1\","
            "\"name\":\"shell\",\"arguments\":\"{}\"}]}") == "");
  // The OLD private envelope: dead, and never prose.
  CHECK(nexus::tui::liveReplyText(
            "{\"messages\":[{\"message\":\"hi\"}],\"tool_calls\":[]}") == "");
  // A truncated JSON string (the closing quote has not arrived yet).
  CHECK(nexus::tui::liveReplyText("{\"content\": \"half a sen") == "");
  // A truncated object with no content member yet.
  CHECK(nexus::tui::liveReplyText("{\"con") == "");
  // An empty stream.
  CHECK(nexus::tui::liveReplyText("") == "");
  CHECK(nexus::tui::liveReplyText("   \n\t ") == "");
  // A JSON object whose content member is not a string.
  CHECK(nexus::tui::liveReplyText("{\"content\": 42}") == "");
}

/// The schema carrier's LIVE streaming: the text appears as the closing
/// quote lands (the escape-aware scan stops at the value's end).
void test_schema_streaming_prefixes() {
  // Before the value's closing quote: nothing yet.
  CHECK(nexus::tui::liveReplyText("{\"content\": \"the ans") == "");
  // The closing quote lands: the value is the reply.
  CHECK(nexus::tui::liveReplyText("{\"content\": \"the ans\"") == "the ans");
}

}  // namespace

int main() {
  test_native_prose_is_the_reply();
  test_schema_message_content_is_extracted();
  test_leaks_and_partials_yield_nothing();
  test_schema_streaming_prefixes();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_live_reply_text\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_live_reply_text\n");
  return 0;
}

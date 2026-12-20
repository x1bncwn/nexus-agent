// Unit tests for src/core/reply_parse.h — the ONE reply-classification
// decision (2026-12-04 one-transport-shape plan, Task 4).
//
// Both carriers parse into the same AssistantReply; the only question the
// engine asks is "final prose, tool calls, or malformed?". The nudge and
// salvage behavior stays in llama_client.cpp — this function is pure.
#include "core/reply_parse.h"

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

rapidjson::Document parse(const std::string& text) {
  rapidjson::Document d;
  d.Parse(text);
  return d;
}

const char* kCall =
    R"({"id":"call_1","type":"function",)"
    R"("function":{"name":"shell","arguments":"{}"}})";

void test_native_final() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(R"({"content":"hi"})");
  CHECK(nexus::classifyReply(nexus::ToolCallMode::native, msg, "", out, err) ==
        nexus::ReplyOutcome::finalReply);
  CHECK(out.content == "hi");
  CHECK(out.toolCalls.empty());
}

void test_native_tool_calls() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg =
      parse(std::string(R"({"content":"","tool_calls":[)") + kCall + "]}");
  CHECK(nexus::classifyReply(nexus::ToolCallMode::native, msg, "", out, err) ==
        nexus::ReplyOutcome::toolCalls);
  CHECK(out.content.empty());  // the prose channel is empty, calls survive
  CHECK(out.toolCalls.size() == 1);
  if (!out.toolCalls.empty()) CHECK(out.toolCalls[0].name == "shell");
}

void test_schema_final() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg;  // unused on the schema carrier
  CHECK(nexus::classifyReply(nexus::ToolCallMode::schema, msg,
                             R"({"content":"hi","tool_calls":[]})", out,
                             err) == nexus::ReplyOutcome::finalReply);
  CHECK(out.content == "hi");
}

void test_schema_tool_calls() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg;
  const std::string text =
      std::string(R"({"content":"","tool_calls":[)") + kCall + "]}";
  CHECK(nexus::classifyReply(nexus::ToolCallMode::schema, msg, text, out,
                             err) == nexus::ReplyOutcome::toolCalls);
  CHECK(out.toolCalls.size() == 1);
}

void test_schema_malformed() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg;
  // Empty content.
  err.clear();
  CHECK(nexus::classifyReply(nexus::ToolCallMode::schema, msg, "", out, err) ==
        nexus::ReplyOutcome::malformed);
  CHECK(!err.empty());
  // A digit-leading scalar: the typed-parse gate, never a member access.
  err.clear();
  CHECK(nexus::classifyReply(nexus::ToolCallMode::schema, msg,
                             "21 of 22 passed", out, err) ==
        nexus::ReplyOutcome::malformed);
  // Truncated JSON (the model hit the token cap mid-message).
  err.clear();
  CHECK(nexus::classifyReply(nexus::ToolCallMode::schema, msg,
                             "{\"content\":\"hi\"", out, err) ==
        nexus::ReplyOutcome::malformed);
  // The OLD private envelope is malformed on this carrier too.
  err.clear();
  CHECK(nexus::classifyReply(nexus::ToolCallMode::schema, msg,
                             R"({"messages":[{"message":"hi"}],"tool_calls":[]})",
                             out, err) == nexus::ReplyOutcome::malformed);
}

void test_native_bad_entry_names_index() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"arguments":"{}"}}]})");
  CHECK(nexus::classifyReply(nexus::ToolCallMode::native, msg, "", out, err) ==
        nexus::ReplyOutcome::malformed);
  CHECK(err.find("tool_calls[0]") != std::string::npos);
}

}  // namespace

int main() {
  test_native_final();
  test_native_tool_calls();
  test_schema_final();
  test_schema_tool_calls();
  test_schema_malformed();
  test_native_bad_entry_names_index();
  if (g_failures) {
    std::fprintf(stderr, "reply_parse: %d failure(s)\n", g_failures);
    return 1;
  }
  return 0;
}

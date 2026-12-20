// Unit tests for src/core/assistant_reply.h — THE one assistant-message
// shape (2026-12-04 one-transport-shape plan, Task 1).
//
// Contract pinned here:
//  1. The NATIVE carrier (a chat-completion message object) parses into
//     AssistantReply{content, toolCalls}.
//  2. The SCHEMA carrier (the JSON text the model wrote) parses into the
//     IDENTICAL typed reply — the two carriers converge, nothing after
//     the parse may differ.
//  3. `arguments` is accepted as a JSON-encoded string (the wire form)
//     AND as an inline object (provider tolerance).
//  4. The flat entry ({id,name,arguments}) is NOT the wire shape — the
//     wire entry is nested ({id,type,function:{name,arguments}}).
//  5. The old private envelope ({"messages":[...],"tool_calls":[...]})
//     is rejected: the schema carrier speaks the native message.
//  6. A scalar/array/truncated root is a parse FAILURE (the typed gate).
//  7. writeAssistantMessage emits the native shape with `arguments` as a
//     STRING, always a tool_calls array, compact (no newline).
//  8. assistantMessageSchema() carries `required` at every object level
//     (the strict-mode pin).
#include "core/assistant_reply.h"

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

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    if (!((a) == (b))) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a,   \
                   #b);                                                        \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

rapidjson::Document parse(const std::string& text) {
  rapidjson::Document d;
  d.Parse(text);
  return d;
}

std::string str(const rapidjson::Value& v) {
  if (!v.IsString()) return std::string();
  return std::string(v.GetString(), v.GetStringLength());
}

const char* kNative =
    R"({"role":"assistant","content":"hi","tool_calls":[)"
    R"({"id":"call_1","type":"function",)"
    R"("function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]})";

void test_native_message() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(kNative);
  CHECK(nexus::parseNativeMessage(msg, out, err));
  CHECK_EQ(out.content, std::string("hi"));
  CHECK_EQ(out.toolCalls.size(), 1u);
  if (out.toolCalls.size() == 1) {
    CHECK_EQ(out.toolCalls[0].id, std::string("call_1"));
    CHECK_EQ(out.toolCalls[0].name, std::string("shell"));
    CHECK(out.toolCalls[0].args.IsObject());
    CHECK_EQ(str(out.toolCalls[0].args["cmd"]), std::string("ls"));
  }
}

void test_native_inline_object_arguments() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(
      R"({"role":"assistant","content":"hi","tool_calls":[)"
      R"({"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":{"cmd":"ls"}}}]})");
  CHECK(nexus::parseNativeMessage(msg, out, err));
  CHECK_EQ(out.toolCalls.size(), 1u);
  if (out.toolCalls.size() == 1)
    CHECK_EQ(str(out.toolCalls[0].args["cmd"]), std::string("ls"));
}

void test_native_without_tool_calls() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(R"({"role":"assistant","content":"hi"})");
  CHECK(nexus::parseNativeMessage(msg, out, err));
  CHECK(out.toolCalls.empty());
  CHECK_EQ(out.content, std::string("hi"));
}

void test_native_non_object() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse("42");
  CHECK(!nexus::parseNativeMessage(msg, out, err));
  CHECK(!err.empty());
}

void test_native_flat_entry_rejected() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(
      R"({"role":"assistant","content":"",)"
      R"("tool_calls":[{"id":"call_1","name":"shell","arguments":"{}"}]})");
  CHECK(!nexus::parseNativeMessage(msg, out, err));
  CHECK(!err.empty());
}

void test_schema_converges_with_native() {
  nexus::AssistantReply native;
  nexus::AssistantReply schema;
  std::string err;
  rapidjson::Document msg = parse(kNative);
  CHECK(nexus::parseNativeMessage(msg, native, err));
  // The schema carrier is the message OBJECT as text (role is the
  // history's business, not the model's — the writer drops it).
  const std::string text =
      R"({"content":"hi","tool_calls":[)"
      R"({"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]})";
  CHECK(nexus::parseSchemaMessage(text, schema, err));
  CHECK_EQ(schema.content, native.content);
  CHECK_EQ(schema.toolCalls.size(), native.toolCalls.size());
  if (schema.toolCalls.size() == 1) {
    CHECK_EQ(schema.toolCalls[0].id, native.toolCalls[0].id);
    CHECK_EQ(schema.toolCalls[0].name, native.toolCalls[0].name);
    CHECK_EQ(str(schema.toolCalls[0].args["cmd"]), std::string("ls"));
  }
}

void test_schema_rejects_non_objects() {
  nexus::AssistantReply out;
  std::string err;
  CHECK(!nexus::parseSchemaMessage("", out, err));
  CHECK(!nexus::parseSchemaMessage("21 of 22 passed", out, err));
  CHECK(!nexus::parseSchemaMessage("[]", out, err));
  CHECK(!nexus::parseSchemaMessage("{\"content\"", out, err));
}

void test_schema_rejects_old_envelope() {
  nexus::AssistantReply out;
  std::string err;
  CHECK(!nexus::parseSchemaMessage(
      R"({"messages":[{"message":"hi"}],"tool_calls":[]})", out, err));
  CHECK(!err.empty());
}

void test_schema_prose_and_calls_survive() {
  nexus::AssistantReply out;
  std::string err;
  CHECK(nexus::parseSchemaMessage(
      R"({"content":"let me check","tool_calls":[)"
      R"({"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{}"}}]})",
      out, err));
  CHECK_EQ(out.content, std::string("let me check"));
  CHECK_EQ(out.toolCalls.size(), 1u);
}

void test_schema_degenerate_empty_reply() {
  nexus::AssistantReply out;
  std::string err;
  // Both empty is a VALID parse — the caller decides what a degenerate
  // turn means; the parser must not invent an error.
  CHECK(nexus::parseSchemaMessage(R"({"content":"","tool_calls":[]})", out,
                                  err));
  CHECK(out.content.empty());
  CHECK(out.toolCalls.empty());
}

void test_write_assistant_message() {
  nexus::AssistantReply reply;
  reply.content = "hi";
  nexus::ToolCall call;
  call.id = "call_1";
  call.name = "shell";
  call.args.SetObject();
  auto& a = call.args.GetAllocator();
  call.args.AddMember("cmd", nexus::makeString("ls", a), a);
  reply.toolCalls.push_back(std::move(call));

  const std::string wire = nexus::writeAssistantMessage(reply);
  rapidjson::Document d = parse(wire);
  CHECK(d.IsObject());
  CHECK_EQ(str(d["role"]), std::string("assistant"));
  CHECK_EQ(str(d["content"]), std::string("hi"));
  CHECK(d["tool_calls"].IsArray());
  CHECK_EQ(d["tool_calls"].Size(), 1u);
  CHECK_EQ(str(d["tool_calls"][0]["function"]["name"]), std::string("shell"));
  CHECK(d["tool_calls"][0]["function"]["arguments"].IsString());
  CHECK_EQ(str(d["tool_calls"][0]["function"]["arguments"]),
           std::string("{\"cmd\":\"ls\"}"));
  CHECK_EQ(str(d["tool_calls"][0]["id"]), std::string("call_1"));
  CHECK_EQ(str(d["tool_calls"][0]["type"]), std::string("function"));
  CHECK(wire.find('\n') == std::string::npos);
}

void test_write_empty_reply() {
  nexus::AssistantReply reply;
  reply.content = "prose only";
  const std::string wire = nexus::writeAssistantMessage(reply);
  rapidjson::Document d = parse(wire);
  CHECK(d["tool_calls"].IsArray());
  CHECK_EQ(d["tool_calls"].Size(), 0u);
  CHECK(wire.find('\n') == std::string::npos);
}

void test_schema_required_at_every_level() {
  const rapidjson::Value& s = nexus::assistantMessageSchema();
  CHECK(s.IsObject());
  CHECK(s.HasMember("required"));
  const rapidjson::Value& item = s["properties"]["tool_calls"]["items"];
  CHECK(item.HasMember("required"));
  CHECK(item["properties"]["function"].HasMember("required"));
}

}  // namespace

int main() {
  test_native_message();
  test_native_inline_object_arguments();
  test_native_without_tool_calls();
  test_native_non_object();
  test_native_flat_entry_rejected();
  test_schema_converges_with_native();
  test_schema_rejects_non_objects();
  test_schema_rejects_old_envelope();
  test_schema_prose_and_calls_survive();
  test_schema_degenerate_empty_reply();
  test_write_assistant_message();
  test_write_empty_reply();
  test_schema_required_at_every_level();
  if (g_failures) {
    std::fprintf(stderr, "assistant_reply: %d failure(s)\n", g_failures);
    return 1;
  }
  return 0;
}

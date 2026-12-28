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
#include "core/history_message.h"
#include "core/session_fold.h"
#include "core/session_projection.h"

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
  CHECK_EQ(out.text(), std::string("hi"));
  CHECK_EQ(out.toolCallCount(), 1u);
  if (out.toolCallCount() == 1) {
    CHECK_EQ(out.toolCallViews()[0]->id, std::string("call_1"));
    CHECK_EQ(out.toolCallViews()[0]->name, std::string("shell"));
    CHECK(out.toolCallViews()[0]->args.IsObject());
    CHECK_EQ(str(out.toolCallViews()[0]->args["cmd"]), std::string("ls"));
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
  CHECK_EQ(out.toolCallCount(), 1u);
  if (out.toolCallCount() == 1)
    CHECK_EQ(str(out.toolCallViews()[0]->args["cmd"]), std::string("ls"));
}

void test_native_without_tool_calls() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document msg = parse(R"({"role":"assistant","content":"hi"})");
  CHECK(nexus::parseNativeMessage(msg, out, err));
  CHECK(!out.hasToolCalls());
  CHECK_EQ(out.text(), std::string("hi"));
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
  CHECK_EQ(schema.text(), native.text());
  CHECK_EQ(schema.toolCallCount(), native.toolCallCount());
  if (schema.toolCallCount() == 1) {
    CHECK_EQ(schema.toolCallViews()[0]->id, native.toolCallViews()[0]->id);
    CHECK_EQ(schema.toolCallViews()[0]->name, native.toolCallViews()[0]->name);
    CHECK_EQ(str(schema.toolCallViews()[0]->args["cmd"]), std::string("ls"));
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
  CHECK_EQ(out.text(), std::string("let me check"));
  CHECK_EQ(out.toolCallCount(), 1u);
}

void test_schema_degenerate_empty_reply() {
  nexus::AssistantReply out;
  std::string err;
  // Both empty is a VALID parse — the caller decides what a degenerate
  // turn means; the parser must not invent an error.
  CHECK(nexus::parseSchemaMessage(R"({"content":"","tool_calls":[]})", out,
                                  err));
  CHECK(out.text().empty());
  CHECK(!out.hasToolCalls());
}

void test_write_assistant_message() {
  nexus::AssistantReply reply;
  reply.setText("hi");
  nexus::ToolCall call;
  call.id = "call_1";
  call.name = "shell";
  call.args.SetObject();
  auto& a = call.args.GetAllocator();
  call.args.AddMember("cmd", nexus::makeString("ls", a), a);
  reply.parts.push_back(nexus::makeToolCallPart(std::move(call)));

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
  // The wire is ONE line (a format invariant — providers and the log
  // pipeline both assume it ✓): a control-character scan, never a content
  // match ✓.
  CHECK(std::none_of(wire.begin(), wire.end(),
                     [](char c) { return c == '\n'; }));
}

void test_write_empty_reply() {
  nexus::AssistantReply reply;
  reply.setText("prose only");
  const std::string wire = nexus::writeAssistantMessage(reply);
  rapidjson::Document d = parse(wire);
  CHECK(d["tool_calls"].IsArray());
  CHECK_EQ(d["tool_calls"].Size(), 0u);
  // The one-line wire invariant ✓ (a control-character scan, not a
  // content match ✓).
  CHECK(std::none_of(wire.begin(), wire.end(),
                     [](char c) { return c == '\n'; }));
}

void test_schema_required_at_every_level() {
  const rapidjson::Value& s = nexus::assistantMessageSchema();
  CHECK(s.IsObject());
  CHECK(s.HasMember("required"));
  const rapidjson::Value& item = s["properties"]["tool_calls"]["items"];
  CHECK(item.HasMember("required"));
  CHECK(item["properties"]["function"].HasMember("required"));
}

// ---------- THE CALL-ID CONTRACT (the 2026-12-15 audit, P1 #1) ----------
// A tool call with a MISSING / NULL / EMPTY id used to parse with an empty
// ToolCall::id. The live writer then shipped tool_call_id:"" while the
// replay projection's pairing guard rejected the empty id and downgraded
// the result to a user turn — the live and replay histories DIVERGED, and
// the unaddressed tool result could draw an HTTP 400. The parse gate now
// SYNTHESIZES a stable id (call_<entry index>) so every downstream writer
// agrees. The projection's orphan guard stays the ONLY downgrade path.

void test_missing_id_synthesized() {
  rapidjson::Document msg = parse(
      R"({"role":"assistant","content":"go","tool_calls":[)"
      R"({"type":"function","function":{"name":"shell","arguments":"{}"}}]})");
  nexus::AssistantReply out;
  std::string err;
  CHECK(nexus::parseNativeMessage(msg, out, err));
  CHECK_EQ(out.toolCallCount(), 1u);
  if (out.hasToolCalls())
    CHECK_EQ(out.toolCallViews()[0]->id, std::string("call_0"));
}

void test_null_and_empty_id_synthesized() {
  nexus::AssistantReply out;
  std::string err;
  rapidjson::Document nul = parse(
      R"({"content":"","tool_calls":[{"id":null,"type":"function",)"
      R"("function":{"name":"shell","arguments":"{}"}}]})");
  CHECK(nexus::parseNativeMessage(nul, out, err));
  CHECK_EQ(out.toolCallCount(), 1u);
  if (out.hasToolCalls())
    CHECK_EQ(out.toolCallViews()[0]->id, std::string("call_0"));

  out = nexus::AssistantReply();
  rapidjson::Document empty = parse(
      R"({"content":"","tool_calls":[{"id":"","type":"function",)"
      R"("function":{"name":"shell","arguments":"{}"}}]})");
  CHECK(nexus::parseNativeMessage(empty, out, err));
  CHECK_EQ(out.toolCallCount(), 1u);
  if (out.hasToolCalls())
    CHECK_EQ(out.toolCallViews()[0]->id, std::string("call_0"));
}

void test_synthesis_uses_entry_index() {
  // A present id keeps ITS value; a missing one takes the entry's index —
  // stable across re-parses (the replay re-parses the logged entry).
  rapidjson::Document msg = parse(
      R"({"content":"","tool_calls":[)"
      R"({"id":"own_1","type":"function","function":{"name":"a","arguments":"{}"}},)"
      R"({"type":"function","function":{"name":"b","arguments":"{}"}},)"
      R"({"id":"own_3","type":"function","function":{"name":"c","arguments":"{}"}},)"
      R"({"type":"function","function":{"name":"d","arguments":"{}"}}]})");
  nexus::AssistantReply out;
  std::string err;
  CHECK(nexus::parseNativeMessage(msg, out, err));
  CHECK_EQ(out.toolCallCount(), 4u);
  if (out.toolCallCount() == 4u) {
    CHECK_EQ(out.toolCallViews()[0]->id, std::string("own_1"));
    CHECK_EQ(out.toolCallViews()[1]->id, std::string("call_1"));
    CHECK_EQ(out.toolCallViews()[2]->id, std::string("own_3"));
    CHECK_EQ(out.toolCallViews()[3]->id, std::string("call_3"));
  }
}

void test_schema_carrier_synthesizes_identically() {
  // The carriers converge: the schema carrier's text parses through the
  // SAME entry gate, so a missing id synthesizes the SAME value.
  const std::string text =
      R"({"content":"go","tool_calls":[)"
      R"({"type":"function","function":{"name":"shell","arguments":"{}"}}]})";
  nexus::AssistantReply nativeOut, schemaOut;
  std::string err;
  rapidjson::Document msg = parse(text);
  CHECK(nexus::parseNativeMessage(msg, nativeOut, err));
  CHECK(nexus::parseSchemaMessage(text, schemaOut, err));
  CHECK_EQ(nativeOut.toolCallCount(), 1u);
  CHECK_EQ(schemaOut.toolCallCount(), 1u);
  if (nativeOut.hasToolCalls() && schemaOut.hasToolCalls()) {
    CHECK_EQ(nativeOut.toolCallViews()[0]->id, std::string("call_0"));
    CHECK_EQ(schemaOut.toolCallViews()[0]->id, nativeOut.toolCallViews()[0]->id);
  }
}

void test_live_and_replay_agree_on_synthesized_id() {
  // THE PARITY PIN (end to end, pure logic): the live round's history
  // writer and the replay projection must ship the SAME addressed result
  // for a logged call whose id was missing.
  //
  // The LOG writer's tool-call block (llama_client.cpp's assistant/message
  // event) with NO id — the shape the 2026-12-15 audit proved diverged.
  const char* kLoggedCall =
      R"({"type":"function","function":{"name":"shell","arguments":"{}"}})";
  std::string entryText = std::string(kLoggedCall);

  // LIVE: parse the entry (the engine's gate) -> the history writer. The
  // gate's input is the whole assistant MESSAGE wrapping the entry.
  rapidjson::Document msg = parse(
      std::string(R"({"role":"assistant","content":"","tool_calls":[)") +
                  entryText + R"(]})");
  nexus::AssistantReply live;
  std::string err;
  CHECK(nexus::parseNativeMessage(msg, live, err));
  CHECK_EQ(live.toolCallCount(), 1u);
  if (live.toolCallCount() != 1u) return;

  rapidjson::Document liveMsgs;
  liveMsgs.SetArray();
  auto& la = liveMsgs.GetAllocator();
  nexus::appendAssistantHistoryMessage(liveMsgs, la, live);
  nexus::appendToolResultMessage(liveMsgs, la, live.toolCallViews()[0]->id, "out");

  // REPLAY: the same entry rides the logged block -> the projection
  // (toolCallsOf) -> the projected writer.
  std::string payload = std::string(
      R"({"role":"assistant","message":{"content":[{"toolCall":)") +
      entryText + R"(}]}})";
  nexus::FoldResult fold;
  fold.nodes.push_back({1, "assistant/message", payload});
  fold.nodes.push_back(
      {2, "tool/result",
       R"({"message":{"role":"tool","toolCallId":"call_0","content":"out"}})"});
  auto proj = nexus::projectSurface(fold);
  CHECK_EQ(proj.size(), 2u);

  rapidjson::Document replayMsgs;
  replayMsgs.SetArray();
  auto& ra = replayMsgs.GetAllocator();
  for (const auto& m : proj)
    nexus::appendProjectedHistoryMessage(replayMsgs, ra, m);

  CHECK_EQ(liveMsgs.Size(), replayMsgs.Size());
  if (liveMsgs.Size() == replayMsgs.Size() && liveMsgs.Size() == 2) {
    // The assistant turns are byte-identical (the ONE writer).
    CHECK(nexus::serializeJson(liveMsgs[0]) == nexus::serializeJson(replayMsgs[0]));
    // The result is ADDRESSED on both paths — role "tool" (never the
    // user-turn downgrade) with the SAME tool_call_id. Member access is
    // guarded (IsObject/HasMember) — a failed assertion must never crash.
    const auto isTool = [](const rapidjson::Value& v) {
      return v.IsObject() && v.HasMember("role") && v["role"].IsString() &&
             std::string(v["role"].GetString()) == "tool";
    };
    CHECK(isTool(liveMsgs[1]));
    CHECK(isTool(replayMsgs[1]));
    if (isTool(liveMsgs[1]) && isTool(replayMsgs[1]) &&
        liveMsgs[1].HasMember("tool_call_id") &&
        replayMsgs[1].HasMember("tool_call_id")) {
      CHECK(std::string(replayMsgs[1]["tool_call_id"].GetString()) ==
            std::string(liveMsgs[1]["tool_call_id"].GetString()));
    }
  }
}

// === The parts union (2026-12-26 reasoning-mirror plan, Task 1) ===
// AssistantReply is an ORDERED parts union — Reasoning / Text / ToolCall —
// the adapter-ready internal model (the OpenAI wire stays the serialization
// target; a future Anthropic/Gemini adapter serializes FROM parts).

void test_parts_ordered_reasoning_text_toolcall() {
  auto doc = parse(R"JSON({
    "role":"assistant",
    "reasoning_content":"The user wants the audit. Let me explore.",
    "content":"Here is the audit.",
    "tool_calls":[{"id":"call_1","type":"function",
      "function":{"name":"read_file","arguments":"{\"path\":\"x\"}"}}]
  })JSON");
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseNativeMessage(doc, reply, err));
  CHECK_EQ(err, std::string(""));
  // THE ORDER: reasoning first, then the prose, then the calls.
  CHECK_EQ(reply.parts.size(), (std::size_t)3);
  CHECK(reply.parts[0].kind == nexus::AssistantPartKind::Reasoning);
  CHECK(reply.parts[1].kind == nexus::AssistantPartKind::Text);
  CHECK(reply.parts[2].kind == nexus::AssistantPartKind::ToolCall);
  CHECK_EQ(reply.parts[0].text, std::string("The user wants the audit. Let me explore."));
  CHECK_EQ(reply.parts[1].text, std::string("Here is the audit."));
  CHECK_EQ(reply.parts[2].call.name, std::string("read_file"));
  // The derived accessors reproduce the old channel fields exactly.
  CHECK_EQ(reply.reasoning(), std::string("The user wants the audit. Let me explore."));
  CHECK_EQ(reply.text(), std::string("Here is the audit."));
  CHECK_EQ(reply.toolCallCount(), (std::size_t)1);
  CHECK(reply.hasToolCalls());
}

void test_parts_empty_reasoning_dropped() {
  auto doc = parse(R"JSON({
    "role":"assistant","reasoning_content":"","content":"prose","tool_calls":[]
  })JSON");
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseNativeMessage(doc, reply, err));
  // opencode :334 — an empty reasoning part is DROPPED at parse.
  CHECK_EQ(reply.parts.size(), (std::size_t)1);
  CHECK(reply.parts[0].kind == nexus::AssistantPartKind::Text);
  CHECK_EQ(reply.reasoning(), std::string(""));
}

void test_parts_reasoning_absent() {
  auto doc = parse(R"JSON({
    "role":"assistant","content":"prose only","tool_calls":[]
  })JSON");
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseNativeMessage(doc, reply, err));
  CHECK_EQ(reply.parts.size(), (std::size_t)1);
  CHECK(reply.parts[0].kind == nexus::AssistantPartKind::Text);
  CHECK_EQ(reply.reasoning(), std::string(""));
  CHECK(!reply.hasToolCalls());
  CHECK_EQ(reply.toolCallCount(), (std::size_t)0);
}

void test_parts_schema_carrier_yields_parts() {
  // The schema carrier's text is the native message — it parses into the
  // SAME parts (no reasoning: the response_format forbids the field, but a
  // tolerant model including it parses as a Reasoning part).
  nexus::AssistantReply a;
  std::string err;
  CHECK(nexus::parseSchemaMessage(
      R"JSON({"content":"prose","tool_calls":[]})JSON", a, err));
  CHECK_EQ(a.parts.size(), (std::size_t)1);
  CHECK(a.parts[0].kind == nexus::AssistantPartKind::Text);
}

void test_parts_roundtrip_pin() {
  // parse → write → re-parse: the text, the calls AND the reasoning survive
  // EXACTLY — carriage is UNIVERSAL (the operator's 2026-12-26 ruling), so
  // writeAssistantMessage emits reasoning_content (matching the production
  // wire writer appendAssistantHistoryMessage) and the round-trip restores it.
  auto doc = parse(R"JSON({
    "role":"assistant","reasoning_content":"thinking...",
    "content":"prose","tool_calls":[{"id":"c1","type":"function",
      "function":{"name":"grep","arguments":"{\"pattern\":\"x\"}"}}]
  })JSON");
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseNativeMessage(doc, reply, err));
  const std::string wire = nexus::writeAssistantMessage(reply);
  auto doc2 = parse(wire);
  nexus::AssistantReply again;
  CHECK(nexus::parseNativeMessage(doc2, again, err));
  CHECK_EQ(again.text(), reply.text());
  CHECK_EQ(again.toolCallCount(), reply.toolCallCount());
  CHECK_EQ(again.reasoning(), std::string("thinking..."));  // universal carriage
  // STRUCTURAL ✓: the member's PRESENCE is read off the PARSED wire ✓ —
  // no substring search ✓.
  auto doc3 = parse(wire);
  CHECK(doc3.HasMember("reasoning_content"));
}

void test_settext_writer() {
  // The error-path writer: setText REPLACES the reply with one Text part
  // (the old `content = X; toolCalls.clear()` pair, one call).
  nexus::AssistantReply reply;
  std::string err;
  auto doc = parse(R"JSON({"role":"assistant","content":"old",
    "tool_calls":[{"id":"c","type":"function",
      "function":{"name":"n","arguments":"{}"}}]})JSON");
  CHECK(nexus::parseNativeMessage(doc, reply, err));
  reply.setText("Error: bad_alloc");
  CHECK_EQ(reply.parts.size(), (std::size_t)1);
  CHECK(reply.parts[0].kind == nexus::AssistantPartKind::Text);
  CHECK_EQ(reply.text(), std::string("Error: bad_alloc"));
  CHECK(!reply.hasToolCalls());
  CHECK_EQ(reply.reasoning(), std::string(""));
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
  test_missing_id_synthesized();
  test_null_and_empty_id_synthesized();
  test_synthesis_uses_entry_index();
  test_schema_carrier_synthesizes_identically();
  test_live_and_replay_agree_on_synthesized_id();
  test_parts_ordered_reasoning_text_toolcall();
  test_parts_empty_reasoning_dropped();
  test_parts_reasoning_absent();
  test_parts_schema_carrier_yields_parts();
  test_parts_roundtrip_pin();
  test_settext_writer();
  if (g_failures) {
    std::fprintf(stderr, "assistant_reply: %d failure(s)\n", g_failures);
    return 1;
  }
  return 0;
}

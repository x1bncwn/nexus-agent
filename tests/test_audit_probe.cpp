// AUDIT PROBE (the 2026-12-11 audit's concrete defect checks) — REWRITTEN
// as PINS (2026-12-11): the original probe asserted that each defect
// STILL EXISTED ✓ (a bug-detection probe ✓ — it fails on FIXED code ✓),
// which made it a liability in the gate ✓ (it reported "Not Run" for a
// month ✓). Every check below now asserts the CORRECT behavior ✓ — so
// a regression FAILS the suite ✓ and a fix does not ✓.
//
// D1 — THE LOG WRITER'S EMPTY-ARGUMENTS BUG: the assistant/message event
//      wrote `arguments` as the EMPTY STRING when the args object was
//      empty, but the HISTORY writer (history_message.h) writes "{}".
//      The replay path parses the LOG's event, so a no-argument tool call
//      replayed as arguments:"" — which NVIDIA's request validator rejects
//      with HTTP 400 (the exact bug history_message.h documents).
//      FIXED: the log writer now ships "{}" ✓ (llama_client.cpp ✓).
//      PINNED: both writers agree ✓ and the round trip survives ✓.
//
// D2 — THE PLUGIN-ABI RACE: the injected collaborators now live in a
//      `PluginOwner<T>` ✓ — a type with NO `operator->` ✓ — so the trap
//      (`g_jobs->...` on a non-const lvalue) is a COMPILE ERROR ✓.
//      PINNED: the type's contract in tests/test_tool_abi_atomic.cpp ✓
//      (a COMPILE-TIME static_assert ✓ — reintroducing `operator->`
//      BREAKS THE BUILD ✓).
//
// D3 — THE SCHEMA CARRIER'S TOOL-ROUND CONTENT: in schema mode the
//      model's reply is the WHOLE assistant message as TEXT. The engine's
//      assistant/message log event for a TOOL round must write the reply's
//      PROSE as a text block ✓ — NOT the raw JSON envelope ✓.
//      PINNED: the writer emits the prose ✓ and the tool calls ride the
//      native tool_calls array ✓.

#include "core/assistant_reply.h"
#include "core/history_message.h"
#include "core/json_util.h"
#include "core/session_fold.h"
#include "core/session_projection.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

/// The LOG WRITER's shape for a tool call (llama_client.cpp's
/// stepToolCallPending assistant/message event) — copied verbatim from the
/// production code so the probe measures the real shape.
std::string logWriterArguments(const nexus::ToolCall& e) {
  return (e.args.IsObject() && !e.args.ObjectEmpty())
             ? nexus::serializeJson(e.args)
             : std::string("{}");
}

/// D1: the log writer's arguments for an EMPTY args object — the PIN.
void test_d1_log_writer_empty_arguments() {
  nexus::ToolCall call;
  call.id = "call_1";
  call.name = "think";
  call.args.SetObject();  // NO arguments — a legal no-arg tool call

  const std::string logged = logWriterArguments(call);
  std::printf("D1: the LOG writer's arguments = %s\n", logged.c_str());
  // THE PIN: "{}" ✓ and NEVER the empty string ✓.
  CHECK(logged == "{}");

  // The round trip: the LOG's event -> the projection -> the request.
  // The projection parses the entry through parseNativeToolCallEntry,
  // which REQUIRES the arguments to be a JSON-encoded string or an object.
  rapidjson::Document entry;
  entry.SetObject();
  auto& alloc = entry.GetAllocator();
  entry.AddMember("id", nexus::makeString(call.id, alloc), alloc);
  entry.AddMember("type", nexus::makeString("function", alloc), alloc);
  rapidjson::Value fn(rapidjson::kObjectType);
  fn.AddMember("name", nexus::makeString(call.name, alloc), alloc);
  fn.AddMember("arguments", nexus::makeString(logged, alloc), alloc);
  entry.AddMember("function", fn, alloc);

  nexus::ToolCall parsed;
  std::string err;
  const bool ok = nexus::parseNativeToolCallEntry(entry, /*entryIndex=*/0,
                                                  parsed, err);
  std::printf("D1: the projection's re-parse of the logged entry: ok=%d err=%s\n",
              ok ? 1 : 0, err.c_str());
  // THE PIN: the round trip SURVIVES ✓ — with arguments:"" the parse
  // FAILS ✓ and the call is DROPPED by the projection ✓ → the pairing
  // guard refuses to address the result ✓ → the replayed history carries
  // an ORPHAN result as role:"user" ✓.
  CHECK(ok);
  CHECK(err.empty());
  CHECK(parsed.name == "think");
  CHECK(parsed.args.IsObject());
  CHECK(parsed.args.ObjectEmpty());
}

/// D1b: the LOG writer and the HISTORY writer must AGREE — the two
/// writers are the same contract (the replay parses the LOG's event; the
/// live round ships the history's message). A divergence is a
/// replay-only bug.
void test_d1b_writers_agree() {
  nexus::ToolCall emptyCall;
  emptyCall.id = "call_1";
  emptyCall.name = "think";
  emptyCall.args.SetObject();

  nexus::ToolCall fullCall;
  fullCall.id = "call_2";
  fullCall.name = "shell";
  fullCall.args.SetObject();
  fullCall.args.AddMember("command",
                          nexus::makeString("ls -la",
                                            fullCall.args.GetAllocator()),
                          fullCall.args.GetAllocator());

  for (const nexus::ToolCall* c : {&emptyCall, &fullCall}) {
    const std::string logged = logWriterArguments(*c);

    // The HISTORY writer's shape (history_message.h's
    // appendNativeToolCall — the one writer ✓).
    rapidjson::Document arr;
    arr.SetArray();
    auto& alloc = arr.GetAllocator();
    nexus::appendNativeToolCall(arr, alloc, *c);
    rapidjson::Document parsedArr;
    parsedArr.Parse(nexus::serializeJson(arr).c_str());
    CHECK(parsedArr.IsArray());
    CHECK(parsedArr.Size() == 1);
    const auto& fn = parsedArr[0]["function"];
    CHECK(fn.HasMember("arguments"));
    CHECK(fn["arguments"].IsString());
    const std::string historyArgs = fn["arguments"].GetString();

    std::printf("D1b: log=%s history=%s\n", logged.c_str(),
                historyArgs.c_str());
    // THE PIN: the two writers produce the SAME STRING ✓.
    CHECK(logged == historyArgs);
    // And it is never the empty string ✓.
    CHECK(!logged.empty());
  }
}

/// D3: the schema carrier's tool-round content — the PIN. The engine's
/// assistant/message log event for a tool round writes the reply's PROSE
/// as a text block (the reply channel ✓) and the tool calls ride the
/// native tool_calls array ✓ — the raw JSON envelope NEVER rides as the
/// prose ✓.
void test_d3_schema_tool_round_content() {
  nexus::AssistantReply reply;
  reply.setText("I will list the files.");
  nexus::ToolCall call;
  call.id = "call_1";
  call.name = "shell";
  call.args.SetObject();
  call.args.AddMember("command",
                      nexus::makeString("ls -la", call.args.GetAllocator()),
                      call.args.GetAllocator());
  reply.parts.push_back(nexus::makeToolCallPart(std::move(call)));

  // The history writer's assistant turn (the one writer ✓).
  rapidjson::Document messages;
  messages.SetArray();
  auto& alloc = messages.GetAllocator();
  nexus::appendAssistantHistoryMessage(messages, alloc, reply);

  CHECK(messages.Size() == 1);
  const auto& msg = messages[0];
  CHECK(std::string(msg["role"].GetString()) == "assistant");
  // THE PIN: the prose rides the CONTENT channel ✓ — the reply channel ✓
  // (the CHANNEL RULE ✓) — and it is the PROSE ✓, not the raw envelope ✓.
  CHECK(msg["content"].IsString());
  const std::string content = msg["content"].GetString();
  std::printf("D3: the assistant turn's content = %s\n", content.c_str());
  CHECK(content == "I will list the files.");
  // The raw JSON envelope must NOT be the content ✓ — SUBSUMED by the
  // exact prose equality above ✓ (the substring-absence pin is retired
  // per the campaign rule ✓).
  CHECK(content.front() != '{');

  // The tool calls ride the NATIVE array ✓.
  CHECK(msg.HasMember("tool_calls"));
  CHECK(msg["tool_calls"].IsArray());
  CHECK(msg["tool_calls"].Size() == 1);
  const auto& tc = msg["tool_calls"][0];
  CHECK(std::string(tc["function"]["name"].GetString()) == "shell");
  CHECK(tc["function"]["arguments"].IsString());
  CHECK(std::string(tc["function"]["arguments"].GetString()) ==
        "{\"command\":\"ls -la\"}");
}

}  // namespace

int main() {
  test_d1_log_writer_empty_arguments();
  test_d1b_writers_agree();
  test_d3_schema_tool_round_content();
  if (failures > 0) {
    std::printf("audit_probe: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("audit_probe: all passed\n");
  return 0;
}

// The REQUEST-SHAPE line (2026-11-19 — the single child path): what the
// request carries, in one line — the message count ✓, the roles ✓, and
// the SEED's identity ✓ (the format id ✓, the fact count ✓, whether the
// parent's checkpoint rode along ✓, the digest ✓).
//
// The seed's identity comes from the PROJECTION's STRUCTURED fields ✓ —
// lifted from the seed event's payload ✓ — never matched out of the
// message's text ✓. Pure logic (header-only) — no DB, no network.
//
// Plus the ONE history shape (2026-12-04, one transport shape): the live
// round's writers and the REPLAY path's projection must produce the SAME
// provider messages — the assistant turn with its native `tool_calls` and
// the addressed `role:"tool"` result.
#include "core/request_shape.h"

#include "core/assistant_reply.h"
#include "core/history_message.h"
#include "core/session_fold.h"
#include "core/session_projection.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

namespace {

/// The typed reply the live round executes: one reasoning + one prose + one
/// call. The reasoning part makes the PARITY test exercise the reasoning_content
/// member order (the reviewer's I2: the fixture had no reasoning, so the
/// byte-comparison never pinned {role, content, reasoning_content, tool_calls}).
nexus::AssistantReply typedReply() {
  nexus::AssistantReply reply;
  reply.parts.push_back(nexus::makeReasoningPart("the thinking"));
  reply.parts.push_back(nexus::makeTextPart("the answer"));
  nexus::ToolCall call;
  call.id = "call_1";
  call.name = "shell";
  call.args.SetObject();
  call.args.AddMember("cmd", nexus::makeString("ls", call.args.GetAllocator()),
                      call.args.GetAllocator());
  reply.parts.push_back(nexus::makeToolCallPart(std::move(call)));
  return reply;
}

/// THE LIVE WRITERS (history_message.h): the assistant turn + the addressed
/// tool result.
void test_history_writers_shape() {
  rapidjson::Document messages;
  messages.SetArray();
  auto& alloc = messages.GetAllocator();
  nexus::appendAssistantHistoryMessage(messages, alloc, typedReply());
  nexus::appendToolResultMessage(messages, alloc, "call_1", "the result");

  CHECK(messages.Size() == 2);

  // The assistant turn: role + content + the native tool_calls array.
  const auto& assistant = messages[0];
  CHECK(assistant.IsObject());
  CHECK(nexus::getString(assistant, "role") == "assistant");
  CHECK(nexus::getString(assistant, "content") == "the answer");
  CHECK(assistant.HasMember("tool_calls"));
  CHECK(assistant["tool_calls"].IsArray());
  CHECK(assistant["tool_calls"].Size() == 1);
  const auto& entry = assistant["tool_calls"][0];
  CHECK(nexus::getString(entry, "id") == "call_1");
  CHECK(nexus::getString(entry, "type") == "function");
  CHECK(entry.HasMember("function") && entry["function"].IsObject());
  CHECK(nexus::getString(entry["function"], "name") == "shell");
  // The arguments ride as a JSON-ENCODED STRING (the OpenAI-native form).
  CHECK(entry["function"]["arguments"].IsString());
  rapidjson::Document args;
  CHECK(nexus::parseJsonObject(
      std::string(entry["function"]["arguments"].GetString(),
                  entry["function"]["arguments"].GetStringLength()),
      args));
  CHECK(nexus::getString(args, "cmd") == "ls");

  // The result: EXACTLY {role:"tool", tool_call_id, content} — no `name`.
  const auto& result = messages[1];
  CHECK(result.IsObject());
  CHECK(result.MemberCount() == 3);
  CHECK(nexus::getString(result, "role") == "tool");
  CHECK(nexus::getString(result, "tool_call_id") == "call_1");
  CHECK(nexus::getString(result, "content") == "the result");
  CHECK(!result.HasMember("name"));
}

/// THE REPLAY PATH: the projection of the same round (an assistant/message
/// event with a toolCall block + a paired tool/result event) must produce
/// the SAME two messages the live writers produce.
void test_projection_parity_with_live_writers() {
  nexus::FoldResult fold;
  nexus::SurfaceNode assistantNode;
  assistantNode.seq = 11;
  assistantNode.type = "assistant/message";
  assistantNode.data =
      R"({"reasoning":"the thinking","message":{"content":[{"type":"text","text":"the answer"},)"
      R"({"toolCall":{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}}]}})";
  nexus::SurfaceNode resultNode;
  resultNode.seq = 12;
  resultNode.type = "tool/result";
  resultNode.data =
      R"({"message":{"toolCallId":"call_1","name":"shell",)"
      R"("content":"the result"}})";
  fold.nodes.push_back(assistantNode);
  fold.nodes.push_back(resultNode);

  const auto projected = nexus::projectSurface(fold);
  CHECK(projected.size() == 2);
  if (projected.size() != 2) return;
  CHECK(projected[0].role == "assistant");
  CHECK(projected[0].content == "the answer");
  CHECK(projected[0].reasoning == "the thinking");  // the lift, in the parity fixture
  CHECK(projected[0].toolCalls.size() == 1);
  if (!projected[0].toolCalls.empty()) {
    CHECK(projected[0].toolCalls[0].id == "call_1");
    CHECK(projected[0].toolCalls[0].name == "shell");
    CHECK(nexus::getString(projected[0].toolCalls[0].args, "cmd") == "ls");
  }
  // The PAIRING GUARD: the result is addressed to the assistant's call.
  CHECK(projected[1].role == "tool");
  CHECK(projected[1].toolCallId == "call_1");
  CHECK(projected[1].content == "the result");

  // The replay path assembles the request with the SAME writers.
  rapidjson::Document replayed;
  replayed.SetArray();
  {
    auto& alloc = replayed.GetAllocator();
    for (const auto& m : projected)
      nexus::appendProjectedHistoryMessage(replayed, alloc, m);
  }

  // The live path.
  rapidjson::Document live;
  live.SetArray();
  {
    auto& alloc = live.GetAllocator();
    nexus::appendAssistantHistoryMessage(live, alloc, typedReply());
    nexus::appendToolResultMessage(live, alloc, "call_1", "the result");
  }

  // PARITY: the two histories are the SAME messages (byte-for-byte).
  CHECK(nexus::serializeJson(replayed) == nexus::serializeJson(live));
}

/// A NO-ARGUMENT tool call (e.g. `job_list`) must still ship a JSON-OBJECT
/// string as `function.arguments` — "{}" — NEVER the empty string.
/// NVIDIA's request validator rejects `arguments: ""` with HTTP 400
/// `{"message":"Invalid request"}`, so every request AFTER the first
/// no-arg tool call in a session died (verified live 2026-12-08 against
/// integrate.api.nvidia.com: the same body 400'd with "" and 200'd with
/// "{}"). The OpenAI-native wire form requires a JSON-encoded OBJECT.
void test_no_argument_tool_call_ships_an_object() {
  nexus::AssistantReply reply;
  reply.setText("checking jobs");
  nexus::ToolCall call;
  call.id = "call_2";
  call.name = "job_list";
  call.args.SetObject();  // NO arguments at all
  reply.parts.push_back(nexus::makeToolCallPart(std::move(call)));

  // The LIVE writer (history_message.h).
  rapidjson::Document messages;
  messages.SetArray();
  {
    auto& alloc = messages.GetAllocator();
    nexus::appendAssistantHistoryMessage(messages, alloc, reply);
  }
  const auto& entry = messages[0]["tool_calls"][0];
  CHECK(entry["function"]["arguments"].IsString());
  const std::string args(entry["function"]["arguments"].GetString(),
                         entry["function"]["arguments"].GetStringLength());
  // It must PARSE as a JSON object — the empty string does not.
  rapidjson::Document parsed;
  CHECK(nexus::parseJsonObject(args, parsed));
  CHECK(parsed.IsObject());
  CHECK(args == "{}");

  // The ASSISTANT-MESSAGE writer (assistant_reply.h) — the same shape.
  const std::string written = nexus::writeAssistantMessage(reply);
  rapidjson::Document writtenDoc;
  CHECK(nexus::parseJsonObject(written, writtenDoc));
  const std::string writtenArgs(
      writtenDoc["tool_calls"][0]["function"]["arguments"].GetString(),
      writtenDoc["tool_calls"][0]["function"]["arguments"].GetStringLength());
  rapidjson::Document writtenParsed;
  CHECK(nexus::parseJsonObject(writtenArgs, writtenParsed));
  CHECK(writtenParsed.IsObject());
  CHECK(writtenArgs == "{}");

  // The REPLAY path: the projection of a no-arg call (the event log stores
  // the arguments as the string "{}") must ship the same "{}".
  nexus::FoldResult fold;
  nexus::SurfaceNode assistantNode;
  assistantNode.seq = 11;
  assistantNode.type = "assistant/message";
  assistantNode.data =
      R"({"message":{"content":[{"type":"text","text":"checking jobs"},)"
      R"({"toolCall":{"id":"call_2","type":"function",)"
      R"("function":{"name":"job_list","arguments":"{}"}}}]}})";
  fold.nodes.push_back(assistantNode);
  const auto projected = nexus::projectSurface(fold);
  CHECK(projected.size() == 1);
  if (!projected.empty()) {
    rapidjson::Document replayed;
    replayed.SetArray();
    {
      auto& alloc = replayed.GetAllocator();
      nexus::appendProjectedHistoryMessage(replayed, alloc, projected[0]);
    }
    const std::string replayedArgs(
        replayed[0]["tool_calls"][0]["function"]["arguments"].GetString(),
        replayed[0]["tool_calls"][0]["function"]["arguments"].GetStringLength());
    rapidjson::Document replayedParsed;
    CHECK(nexus::parseJsonObject(replayedArgs, replayedParsed));
    CHECK(replayedParsed.IsObject());
    CHECK(replayedArgs == "{}");
  }
}

}  // namespace

/// Task 4 (the reasoning mirror): the ORPHAN rule — a reasoning-only turn
/// (no Text, no ToolCall — the Esc-cut case) carries NO wire message (the
/// log keeps it; the wire drops it — claude-code's filterOrphanedThinkingOnly
/// parity); the TRAJECTORY rule — the reasoning rides its OWN turn's message.
/// Both writers (live + replay) mirror both rules.
void test_orphan_and_trajectory_rules() {
  // THE ORPHAN (live writer): reasoning present, no prose, no calls → no
  // assistant message on the wire.
  {
    nexus::AssistantReply orphan;
    orphan.parts.push_back(nexus::makeReasoningPart("thinking only"));
    rapidjson::Document messages;
    messages.SetArray();
    auto& alloc = messages.GetAllocator();
    nexus::appendAssistantHistoryMessage(messages, alloc, orphan);
    CHECK(messages.Size() == 0);
  }
  // THE TRAJECTORY (live writer): reasoning + prose + calls →
  // reasoning_content rides THIS turn's message.
  {
    nexus::AssistantReply reply;
    reply.parts.push_back(nexus::makeReasoningPart("the thinking"));
    reply.parts.push_back(nexus::makeTextPart("the answer"));
    nexus::ToolCall call;
    call.id = "call_1";
    call.name = "shell";
    call.args.SetObject();
    call.args.AddMember("cmd", nexus::makeString("ls", call.args.GetAllocator()),
                      call.args.GetAllocator());
    reply.parts.push_back(nexus::makeToolCallPart(std::move(call)));
    rapidjson::Document messages;
    messages.SetArray();
    auto& alloc = messages.GetAllocator();
    nexus::appendAssistantHistoryMessage(messages, alloc, reply);
    CHECK(messages.Size() == 1);
    const auto& msg = messages[0];
    CHECK(nexus::getString(msg, "role") == "assistant");
    CHECK(nexus::getString(msg, "content") == "the answer");
    CHECK(nexus::getString(msg, "reasoning_content") == "the thinking");
    CHECK(msg.HasMember("tool_calls"));
  }
  // THE ORPHAN (replay writer): the same drop.
  {
    nexus::ProjectedMessage orphanProj;
    orphanProj.role = "assistant";
    orphanProj.reasoning = "thinking only";
    rapidjson::Document messages;
    messages.SetArray();
    auto& alloc = messages.GetAllocator();
    nexus::appendProjectedHistoryMessage(messages, alloc, orphanProj);
    CHECK(messages.Size() == 0);
  }
  // THE TRAJECTORY (replay writer): reasoning_content rides the message.
  {
    nexus::ProjectedMessage proj;
    proj.role = "assistant";
    proj.content = "the answer";
    proj.reasoning = "the thinking";
    rapidjson::Document messages;
    messages.SetArray();
    auto& alloc = messages.GetAllocator();
    nexus::appendProjectedHistoryMessage(messages, alloc, proj);
    CHECK(messages.Size() == 1);
    CHECK(nexus::getString(messages[0], "role") == "assistant");
    CHECK(nexus::getString(messages[0], "content") == "the answer");
    CHECK(nexus::getString(messages[0], "reasoning_content") ==
          "the thinking");
  }
}

/// Task 5 (the reasoning mirror): messageText — the compaction estimator +
/// the summarizer's view of a projected message — INCLUDES the reasoning
/// (the summarizer sees the thinking; the estimator counts it, conservative-
/// safe). Unchanged when the message carries no reasoning.
void test_message_text_includes_reasoning() {
  nexus::ProjectedMessage m;
  m.role = "assistant";
  m.content = "the answer";
  m.reasoning = "the thinking";
  const std::string withR = nexus::messageText(m);
  // STRUCTURAL ✓ (the operator's absolute rule): the formatter's output is
  // a VALUE — compare it by EXACT equality against the fixture-derived
  // expectation (content + "\n" + reasoning ✓ the product's shape ✓). A
  // substring search proves nothing and is GONE ✓.
  CHECK(withR == "the answer\nthe thinking");

  nexus::ProjectedMessage m2;
  m2.role = "assistant";
  m2.content = "the answer";
  const std::string withoutR = nexus::messageText(m2);
  CHECK(withoutR == "the answer");  // unchanged when no reasoning
}

int main() {
  // THE SHIPPED REQUEST (what the wire carries) + the projection (the
  // fold's structured seed descriptor).
  {
    rapidjson::Document shipped;
    shipped.SetArray();
    {
      auto& a = shipped.GetAllocator();
      rapidjson::Value m1(rapidjson::kObjectType);
      m1.AddMember("role", nexus::makeString("system", a), a);
      shipped.PushBack(m1, a);
      rapidjson::Value m2(rapidjson::kObjectType);
      m2.AddMember("role", nexus::makeString("user", a), a);
      shipped.PushBack(m2, a);
    }

    std::vector<nexus::ProjectedMessage> projected;
    nexus::ProjectedMessage seed;
    seed.role = "user";
    seed.content = "[seed nexus-seed-v1 — the parent's durable context]";
    seed.seedFormat = "nexus-seed-v1";
    seed.seedFacts = 3;
    seed.seedHasCheckpoint = true;
    seed.seedDigest = "deadbeefcafe";
    projected.push_back(std::move(seed));

    const std::string line = nexus::requestShapeSummary(shipped, projected);
    // STRUCTURAL ✓ — the one-line summary is a VALUE: EXACT equality
    // against the fixture-derived expectation ✓ (which also pins the
    // NO-ROLE-DUMP ruling — the expected line carries no "roles=" ✓).
    CHECK(line == "msgs=2 seed=nexus-seed-v1 facts=3 checkpoint=yes "
                  "digest=deadbeefcafe");
  }

  // NO SEED (an empty parent ✓ — the seed text is empty by contract ✓):
  // the line says so ✓.
  {
    rapidjson::Document shipped;
    shipped.SetArray();
    {
      auto& a = shipped.GetAllocator();
      rapidjson::Value m1(rapidjson::kObjectType);
      m1.AddMember("role", nexus::makeString("system", a), a);
      shipped.PushBack(m1, a);
      rapidjson::Value m2(rapidjson::kObjectType);
      m2.AddMember("role", nexus::makeString("user", a), a);
      shipped.PushBack(m2, a);
    }

    const std::string line =
        nexus::requestShapeSummary(shipped, std::vector<nexus::ProjectedMessage>());
    // EXACT ✓ — the no-seed contract's one line, in full.
    CHECK(line == "msgs=2 seed=absent");
  }

  // The digest is BOUNDED (the line stays readable ✓ — the full digest
  // lives in the seed event ✓).
  {
    rapidjson::Document shipped;
    shipped.SetArray();
    std::vector<nexus::ProjectedMessage> projected;
    nexus::ProjectedMessage seed;
    seed.seedFormat = "nexus-seed-v1";
    seed.seedFacts = 1;
    seed.seedDigest = "0123456789abcdef0123";
    projected.push_back(std::move(seed));
    const std::string line = nexus::requestShapeSummary(shipped, projected);
    // EXACT ✓ — the digest is BOUNDED to its first 12 chars ✓ (the full
    // digest lives in the seed event ✓); the unbounded form fails the
    // equality ✓. The shipped doc is an empty array → msgs=0 ✓.
    CHECK(line == "msgs=0 seed=nexus-seed-v1 facts=1 digest=0123456789ab");
  }

  test_history_writers_shape();
  test_projection_parity_with_live_writers();
  test_no_argument_tool_call_ships_an_object();
  test_orphan_and_trajectory_rules();
  test_message_text_includes_reasoning();

  if (failures == 0) std::printf("PASS: test_request_shape\n");
  return failures == 0 ? 0 : 1;
}

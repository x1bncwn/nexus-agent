// The typed session log's PROJECTION (Phase 2, 2026-11-12): the surface ->
// the provider's messages.
//
// The surface's nodes become the messages the request ships, in order: the
// system node first (the stable prefix), then the operator's messages, the
// assistant's replies and the tool results.
#include "core/session_projection.h"
#include "core/tool_output.h"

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

int main() {
  nexus::FoldResult f;
  f.nodes.push_back({0, "system/message",
                     "{\"role\":\"system\",\"message\":{\"content\":\"SYS\"}}"});
  f.nodes.push_back({1, "user/message",
                     "{\"role\":\"user\",\"message\":{\"content\":\"U\"}}"});
  f.nodes.push_back({2, "assistant/message",
                     "{\"role\":\"assistant\",\"message\":{\"content\":\"A\"}}"});
  f.nodes.push_back({3, "tool/result",
                     "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\","
                     "\"content\":\"R\"}}"});
  auto msgs = nexus::projectSurface(f);
  CHECK(msgs.size() == 4);
  if (msgs.size() == 4) {
    CHECK(msgs[0].role == "system" && msgs[0].content == "SYS");
    CHECK(msgs[1].role == "user" && msgs[1].content == "U");
    CHECK(msgs[2].role == "assistant" && msgs[2].content == "A");
    // The tool result is UNPAIRED (the assistant above carries no tool
    // calls ✓) — so it rides as the folded user row ✓ (the legacy shape
    // ✓). A role=tool message without its assistant's tool_calls is
    // INVALID for the provider (HTTP 400 ✓ — the live defect ✓).
    CHECK(msgs[3].role == "user");
    CHECK(msgs[3].content == "R");
    CHECK(msgs[3].toolCallId.empty());
  }

  // THE PAIRING GUARD: a tool result whose call id is NOT in the
  // preceding assistant's tool_calls rides as the folded user row ✓
  // (the provider rejects an orphan tool message ✓).
  {
    nexus::FoldResult g;
    g.nodes.push_back({0, "assistant/message",
                       "{\"role\":\"assistant\",\"message\":{\"content\":["
                       "{\"type\":\"text\",\"text\":\"calling\"},"
                       "{\"toolCall\":{\"id\":\"c9\",\"name\":\"shell\"}}]}}"});
    g.nodes.push_back({1, "tool/result",
                       "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\","
                       "\"content\":\"R\"}}"});
    auto m = nexus::projectSurface(g);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      CHECK(m[0].role == "assistant");
      CHECK(m[1].role == "user");   // the ids do not match ✓
      CHECK(m[1].content == "R");
      CHECK(m[1].toolCallId.empty());
    }
  }

  // THE BACKFILLED tool result (the legacy rows carry no call id ✓): the
  // folded user row ✓ (the legacy shape ✓).
  {
    nexus::FoldResult h;
    h.nodes.push_back({0, "tool/result",
                       "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"\","
                       "\"content\":\"Tool results:\\n...\"}}"});
    auto m = nexus::projectSurface(h);
    CHECK(m.size() == 1);
    if (m.size() == 1) {
      CHECK(m[0].role == "user");
      CHECK(m[0].toolCallId.empty());
    }
  }

  // The assistant's tool-call blocks (the native transport's entries).
  {
    nexus::FoldResult g;
    g.nodes.push_back({0, "assistant/message",
                       "{\"role\":\"assistant\",\"message\":{\"content\":["
                       "{\"type\":\"text\",\"text\":\"calling\"},"
                       "{\"toolCall\":{\"id\":\"c1\",\"type\":\"function\","
                       "\"function\":{\"name\":\"shell\","
                       "\"arguments\":\"{}\"}}}]}}"});
    auto m = nexus::projectSurface(g);
    CHECK(m.size() == 1);
    if (m.size() == 1) {
      CHECK(m[0].content == "calling");
      // The calls are TYPED (the projection parses them ONCE).
      CHECK(m[0].toolCalls.size() == 1);
      if (!m[0].toolCalls.empty()) {
        CHECK(m[0].toolCalls[0].id == "c1");
        CHECK(m[0].toolCalls[0].name == "shell");
      }
    }
  }

  // A developer message (the settle notice's type) keeps its role.
  {
    nexus::FoldResult h;
    h.nodes.push_back({0, "developer/message",
                       "{\"role\":\"developer\",\"message\":{\"content\":\"NOTICE\"}}"});
    auto m = nexus::projectSurface(h);
    CHECK(m.size() == 1);
    if (m.size() == 1) {
      CHECK(m[0].role == "developer");
      CHECK(m[0].content == "NOTICE");
    }
  }

  // The native pairing: the assistant's message carries its tool calls and
  // the result is a role=tool message with the call id — the model sees its
  // own calls (the shape the legacy folded rows could not express ✓).
  {
    nexus::FoldResult f;
    f.nodes.push_back({0, "assistant/message",
                       "{\"role\":\"assistant\",\"message\":{\"content\":["
                       "{\"type\":\"text\",\"text\":\"calling\"},"
                       "{\"toolCall\":{\"id\":\"c1\",\"type\":\"function\","
                       "\"function\":{\"name\":\"shell\","
                       "\"arguments\":\"{}\"}}}]}}"});
    f.nodes.push_back({1, "tool/result",
                       "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\","
                       "\"content\":\"42\"}}"});
    auto m = nexus::projectSurface(f);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      CHECK(m[0].role == "assistant");
      CHECK(m[0].content == "calling");
      CHECK(m[0].toolCalls.size() == 1);
      if (!m[0].toolCalls.empty()) CHECK(m[0].toolCalls[0].id == "c1");
      CHECK(m[1].role == "tool");  // the pairing ✓
      CHECK(m[1].toolCallId == "c1");
      CHECK(m[1].content == "42");
    }
  }

  // The MODEL'S COPY IS BOUNDED (2026-11-14): a huge tool result is
  // capped in the projection ✓ — the LOG keeps the full output ✓ (the
  // record is complete ✓ — only the model's copy is bounded ✓).
  {
    std::string big;
    for (int i = 0; i < 40 * 1024; ++i) big += "x";
    nexus::FoldResult g;
    g.nodes.push_back({0, "assistant/message",
                       "{\"role\":\"assistant\",\"message\":{\"content\":["
                       "{\"type\":\"text\",\"text\":\"calling\"},"
                       "{\"toolCall\":{\"id\":\"c1\",\"type\":\"function\","
                       "\"function\":{\"name\":\"shell\","
                       "\"arguments\":\"{}\"}}}]}}"});
    g.nodes.push_back({1, "tool/result",
                       "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\","
                       "\"content\":\"" + big + "\"}}"});
    auto m = nexus::projectSurface(g);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      // The truncation marker's WORDING is the product's ✓ never pinned
      // ✓ (degraded — the SIZE bounds carry the cut ✓: smaller than the
      // fixture ✓, within the cap ✓).
      CHECK(m[1].content.size() < big.size());
      CHECK(m[1].content.size() <= nexus::ToolOutputLimits().maxBytes + 512);
    }
  }

  // THE THINK TOOL'S MODEL-VISIBLE RESULT IN THE REPLAY (the operator's
  // finding, 2026-12-23): a resumed session reconstructs the model's context
  // from the log via projectSurface — the think ack ("noted.") must NOT ride
  // the model's copy there either (the model INTERPRETED it as user input
  // and answered the ack). The projection carries the tool NAME, so the same
  // decoupling applies: think → empty; every other tool rides (bounded). The
  // UI is unaffected — it paints from the log EVENTS (which keep "noted.").
  {
    nexus::FoldResult t;
    t.nodes.push_back({0, "assistant/message",
                       "{\"role\":\"assistant\",\"message\":{\"content\":["
                       "{\"type\":\"text\",\"text\":\"thinking\"},"
                       "{\"toolCall\":{\"id\":\"c1\",\"type\":\"function\","
                       "\"function\":{\"name\":\"think\","
                       "\"arguments\":\"{\\\"thought\\\":\\\"hmm\\\"}\"}}}]}}"});
    t.nodes.push_back({1, "tool/result",
                       "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\","
                       "\"name\":\"think\",\"content\":\"noted.\"}}"});
    auto m = nexus::projectSurface(t);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      CHECK(m[1].role == "tool");
      CHECK(m[1].name == "think");
      CHECK(m[1].content == "");  // the ack does NOT ride the model's copy
    }
  }

  // THE SEED'S STRUCTURED DESCRIPTOR (2026-11-19 — the single child path):
  // the seed event's payload carries the handoff's identity as STRUCTURED
  // data ✓ — the format id ✓, the fact count ✓, whether the parent's
  // checkpoint rode along ✓, and the digest ✓. The projection LIFTS those
  // fields ✓ (the request-shape log reads them ✓ — no text matching ✓).
  {
    nexus::FoldResult g;
    g.nodes.push_back({0, "user/message",
                       "{\"surfaceOp\":\"append\",\"role\":\"user\","
                       "\"message\":{\"content\":\"[seed nexus-seed-v1 ...]\"},"
                       "\"seed\":{\"format\":\"nexus-seed-v1\",\"facts\":3,"
                       "\"checkpoint\":true,\"digest\":\"deadbeef\"}}"});
    g.nodes.push_back({1, "user/message",
                       "{\"role\":\"user\",\"message\":{\"content\":\"the task\"}}"});
    auto m = nexus::projectSurface(g);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      CHECK(m[0].seedFormat == "nexus-seed-v1");
      CHECK(m[0].seedFacts == 3);
      CHECK(m[0].seedHasCheckpoint == true);
      CHECK(m[0].seedDigest == "deadbeef");
      // A message WITHOUT the descriptor carries no seed identity ✓.
      CHECK(m[1].seedFormat.empty());
      CHECK(m[1].seedFacts == 0);
      CHECK(m[1].seedHasCheckpoint == false);
      CHECK(m[1].seedDigest.empty());
    }
  }

  // THE LIVE-VS-REPLAY IDENTITY (2026-12-12, the I4 pin ✓): the REPLAY
  // path's projection ✓ (the tool/result node's content ✓) and the LIVE
  // path's call ✓ (the same helper the engine appends ✓) must produce
  // BYTE-IDENTICAL output ✓ for the SAME raw log string ✓ — otherwise a
  // resumed session would show the model a different tool result than the
  // live session did ✓ (the 422 class: one copy clean, the other not ✓).
  {
    // A tainted envelope (a binary payload in an UN-INSPECTED field ✓).
    std::string data;
    for (int i = 0; i < 7; ++i) data.push_back(static_cast<char>(0x01));
    rapidjson::Document env;
    env.SetObject();
    auto& a = env.GetAllocator();
    env.AddMember("exit_code", nexus::makeInt(0), a);
    env.AddMember("data", nexus::makeString(data, a), a);
    const std::string raw = nexus::serializeJson(env);

    // THE LIVE PATH ✓ — the engine's exact call ✓.
    const std::string live = nexus::truncateToolResult(raw);
    // THE REPLAY PATH ✓ — the projection's exact call ✓.
    nexus::FoldResult g;
    g.nodes.push_back({0, "assistant/message",
                       "{\"role\":\"assistant\",\"message\":{\"content\":["
                       "{\"type\":\"text\",\"text\":\"calling\"},"
                       "{\"toolCall\":{\"id\":\"c1\",\"type\":\"function\","
                       "\"function\":{\"name\":\"shell\","
                       "\"arguments\":\"{}\"}}}]}}"});
    // The tool/result node's payload ✓ — built through RapidJSON ✓ (no
    // hand-rolled escaping ✓ — the raw string carries control bytes ✓).
    rapidjson::Document node;
    node.SetObject();
    {
      auto& na = node.GetAllocator();
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("role", nexus::makeString("tool", na), na);
      msg.AddMember("toolCallId", nexus::makeString("c1", na), na);
      msg.AddMember("content", nexus::makeString(raw, na), na);
      node.AddMember("message", msg, na);
    }
    g.nodes.push_back({1, "tool/result", nexus::serializeJson(node)});
    auto m = nexus::projectSurface(g);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      CHECK(m[1].content == live);
      // The bytes never ride either copy ✓ — typed: the projected
      // content EQUALS the live path's output ✓ (above ✓) and the live
      // output IS the engine's own truncateToolResult ✓ — its data
      // member is PARSED and equals the binary marker wired to the
      // fixture's own count ✓ (7 ✓ — runtime-vs-runtime ✓; the marker
      // carries no control bytes ✓ — the \x01 absence is subsumed ✓).
      rapidjson::Document doc;
      CHECK(nexus::parseJsonObject(live, doc));
      CHECK(nexus::getString(doc, "data") ==
            nexus::tool_output_detail::binaryMarker(7));
    }
  }

  // Task 3 (the reasoning mirror, 2026-12-26): an assistant/message event
  // with a `reasoning` member LIFTS onto ProjectedMessage.reasoning; a
  // legacy event (no member — the resumed-pre-migration pin) yields empty.
  {
    nexus::FoldResult rf;
    rf.nodes.push_back({0, "assistant/message",
                        "{\"role\":\"assistant\",\"reasoning\":\"The thinking.\","
                        "\"message\":{\"content\":\"A\"}}"});
    rf.nodes.push_back({1, "assistant/message",
                        "{\"role\":\"assistant\",\"message\":{\"content\":\"B\"}}"});
    auto m = nexus::projectSurface(rf);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
      CHECK(m[0].reasoning == "The thinking.");
      CHECK(m[0].content == "A");
      // THE LEGACY PIN ✓ — no member, no reasoning (the pre-migration log).
      CHECK(m[1].reasoning.empty());
      CHECK(m[1].content == "B");
    }
  }

  if (failures == 0) std::printf("PASS: test_session_projection\n");  return failures == 0 ? 0 : 1;
}

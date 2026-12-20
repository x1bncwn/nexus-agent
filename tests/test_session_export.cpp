// The session export (2026-11-13): markdown for humans (opencode's TUI
// shape ✓) and JSON for machines (the typed log ✓).
//
// The contract: the export reads the FOLD (the surface ✓) — the exported
// transcript is what the MODEL saw ✓, not the raw log's plumbing.
#include "core/session_export.h"

#include "core/json_util.h"

#include <cstdio>
#include <sstream>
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
  std::vector<nexus::SessionEvent> events;
  events.push_back({0, "system/message",
                    "{\"role\":\"system\",\"message\":{\"content\":\"SYS\"}}"});
  events.push_back({1, "user/message",
                    "{\"role\":\"user\",\"message\":{\"content\":\"hello\"}}"});
  events.push_back({2, "assistant/message",
                    "{\"role\":\"assistant\",\"message\":{\"content\":["
                    "{\"type\":\"text\",\"text\":\"hi\"},"
                    // THE NATIVE tool-call entry (2026-12-04, one transport
                    // shape): {id,type,function:{name,arguments}} — the
                    // projection parses it into the typed ToolCall ✓ and
                    // the PAIRING GUARD needs it to address the result ✓.
                    "{\"toolCall\":{\"id\":\"c1\",\"type\":\"function\","
                    "\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}}}"
                    "]}}"});
  events.push_back({3, "tool/call",
                    "{\"toolCall\":{\"id\":\"c1\",\"name\":\"shell\"}}"});
  events.push_back({4, "tool/result",
                    "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\","
                    "\"content\":\"ran\"}}"});
  events.push_back({5, "user/message",
                    "{\"role\":\"user\",\"message\":{\"content\":\"thanks\"}}"});

  // --- the markdown (the human shape) -------------------------------------
  {
    const std::string md =
        nexus::exportSessionMarkdown(events, "the gate run", "s-1");
    CHECK(md.rfind("# the gate run", 0) == 0);
    CHECK(md.find("**Session ID:** s-1") != std::string::npos);
    CHECK(md.find("## User") != std::string::npos);
    CHECK(md.find("hello") != std::string::npos);
    CHECK(md.find("## Assistant") != std::string::npos);
    CHECK(md.find("hi") != std::string::npos);
    CHECK(md.find("## Tool") != std::string::npos);
    CHECK(md.find("ran") != std::string::npos);
    // The system prompt is NOT part of the transcript ✓ (it is the agent's
    // own prefix ✓ — the operator's export does not need it ✓).
    CHECK(md.find("SYS") == std::string::npos);
    // The untitled label falls back to the id ✓.
    const std::string md2 = nexus::exportSessionMarkdown(events, "", "s-2");
    CHECK(md2.rfind("# s-2", 0) == 0);
  }

  // --- the JSON (the machine shape) ----------------------------------------
  {
    const std::string js =
        nexus::exportSessionJson(events, "the gate run", "s-1");
    rapidjson::Document root;
    CHECK(nexus::parseJson(js, root));
    CHECK(root.IsObject());
    if (root.IsObject()) {
      CHECK(nexus::getString(root["session"], "id") == "s-1");
      CHECK(nexus::getString(root["session"], "title") == "the gate run");
      // The surface: the projected messages ✓.
      CHECK(root["surface"].IsArray());
      if (root["surface"].IsArray()) {
        bool sawUser = false, sawTool = false;
        for (const auto& m : root["surface"].GetArray()) {
          if (nexus::getString(m, "role") == "user" &&
              nexus::getString(m, "content") == "hello")
            sawUser = true;
          if (nexus::getString(m, "role") == "tool") sawTool = true;
        }
        CHECK(sawUser);
        CHECK(sawTool);
      }
      // The raw log rides along ✓ (the record ✓).
      CHECK(root["events"].IsArray());
      if (root["events"].IsArray())
        CHECK(root["events"].Size() == events.size());
    }
  }

  if (failures == 0) std::printf("PASS: test_session_export\n");
  return failures == 0 ? 0 : 1;
}

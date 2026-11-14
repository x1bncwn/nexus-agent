// The session export (2026-11-13): markdown for humans (opencode's TUI
// shape ✓) and JSON for machines (the typed log ✓).
//
// The contract: the export reads the FOLD (the surface ✓) — the exported
// transcript is what the MODEL saw ✓, not the raw log's plumbing.
#include "core/session_export.h"

#include <json/json.h>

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
                    "{\"toolCall\":{\"id\":\"c1\",\"name\":\"shell\"}}]}}"});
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
    Json::Value root;
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream is(js);
    CHECK(Json::parseFromStream(rb, is, &root, &errs));
    CHECK(root.isObject());
    if (root.isObject()) {
      CHECK(root["session"]["id"].asString() == "s-1");
      CHECK(root["session"]["title"].asString() == "the gate run");
      // The surface: the projected messages ✓.
      CHECK(root["surface"].isArray());
      if (root["surface"].isArray()) {
        bool sawUser = false, sawTool = false;
        for (const auto& m : root["surface"]) {
          if (m["role"].asString() == "user" &&
              m["content"].asString() == "hello")
            sawUser = true;
          if (m["role"].asString() == "tool") sawTool = true;
        }
        CHECK(sawUser);
        CHECK(sawTool);
      }
      // The raw log rides along ✓ (the record ✓).
      CHECK(root["events"].isArray());
      if (root["events"].isArray())
        CHECK(root["events"].size() == events.size());
    }
  }

  if (failures == 0) std::printf("PASS: test_session_export\n");
  return failures == 0 ? 0 : 1;
}

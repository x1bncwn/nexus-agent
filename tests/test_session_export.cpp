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

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓).
static std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      out.push_back(text.substr(pos));
      break;
    }
    out.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// The number of lines that EXACTLY equal the given line ✓.
static int countLinesEqual(const std::string& text, const std::string& line) {
  int n = 0;
  for (const auto& l : splitLines(text))
    if (l == line) ++n;
  return n;
}

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  return countLinesEqual(text, line) > 0;
}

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
    // Typed ✓ — the FIRST LINE is EXACT ✓: "# " + the fixture's own
    // title ✓ (echo-class framing ✓). The Session-ID line's WORDING and
    // the section headings are the product's ✓ never pinned ✓ (degraded
    // ✓ — the content lines + the JSON shape below carry the export ✓;
    // the session id itself is pinned in the JSON ✓).
    const auto mdLines = splitLines(md);
    CHECK(!mdLines.empty() && mdLines[0] == "# the gate run");
    // The fixture's OWN content rides as EXACT lines ✓ (the projection's
    // content between the blank separators ✓); the system prefix NEVER
    // rides ✓ (exact-line absence ✓ — the skip is the product's rule ✓).
    CHECK(hasExactLine(md, "hello"));
    CHECK(hasExactLine(md, "hi"));
    CHECK(hasExactLine(md, "ran"));
    CHECK(countLinesEqual(md, "SYS") == 0);
    // The untitled label falls back to the id ✓ — the FIRST LINE is
    // EXACT ✓: "# " + the fixture's own session id ✓.
    const std::string md2 = nexus::exportSessionMarkdown(events, "", "s-2");
    const auto md2Lines = splitLines(md2);
    CHECK(!md2Lines.empty() && md2Lines[0] == "# s-2");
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

// THE DETERMINISTIC EXTRACTOR — the pure pins (the memory_sketch.h
// pattern ✓): fixture spans → expected records; no DB, no network, no
// thread ✓. WHAT THIS PINS:
//   1. THE STRUCTURED TIER — the shell tool's argv shapes (bin+args,
//      pipeline, sequence) and the file tools' path/pattern members emit
//      at kExtractConfidenceStructured ✓; identical calls dedup ✓; the
//      legacy free-form `command` shape (refused by the tool ✓) emits
//      NOTHING ✓; an unparseable arguments payload skips the event ✓.
//   2. THE PROSE TIER — a signal-phrase clause (decision / convention /
//      gotcha / operator constraint ✓) emits at kExtractConfidenceProse ✓.
//   3. THE REASONING TIER — the `reasoning` member's signal clauses emit
//      at kExtractConfidenceReasoning ✓ (the content tier stays separate ✓).
//   4. THE PRECISION PROMISE — an ambiguous span (no structure, no
//      signal) emits NOTHING ✓; tool RESULTS are NOT a source ✓; an empty
//      input emits NOTHING ✓.
#include "../src/core/memory_extract.h"

#include <cstdio>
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

using nexus::SessionEvent;

/// A tool/call event ✓ — the typed-log's shape ✓ (name + the arguments
/// JSON as a STRING member ✓).
static SessionEvent toolCall(const std::string& name,
                             const std::string& argsJson) {
  SessionEvent ev;
  ev.type = "tool/call";
  ev.data = "{\"name\":\"" + name + "\",\"arguments\":\"" + argsJson + "\"}";
  return ev;
}

/// The argsJson's quotes escaped for embedding inside the event's
/// arguments STRING ✓.
static std::string esc(const std::string& s) {
  std::string out;
  for (char ch : s) {
    if (ch == '"') out += "\\\"";
    else if (ch == '\\') out += "\\\\";
    else out += ch;
  }
  return out;
}

static SessionEvent shellCall(const std::string& argsJson) {
  return toolCall("shell", esc(argsJson));
}

static SessionEvent msgEvent(const std::string& type,
                             const std::string& content) {
  SessionEvent ev;
  ev.type = type;
  ev.data = "{\"message\":{\"role\":\"assistant\",\"content\":\"" + content +
            "\"}}";
  return ev;
}

int main() {
  // 1. STRUCTURED — the shell bin+args shape ✓.
  {
    const std::vector<SessionEvent> events = {
        shellCall(R"JSON({"bin":"cmake","args":["--build","build"]})JSON")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) {
      CHECK(recs[0].fact == "ran the command: cmake --build build");
      CHECK(recs[0].confidence == nexus::kExtractConfidenceStructured);
      CHECK(recs[0].status == "open");
    }
  }
  // 1b. STRUCTURED — bin without args ✓ (the empty args array is valid ✓).
  {
    const std::vector<SessionEvent> events = {
        shellCall(R"JSON({"bin":"ctest"})JSON")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) CHECK(recs[0].fact == "ran the command: ctest");
  }
  // 1c. STRUCTURED — pipeline + sequence shapes ✓.
  {
    const std::vector<SessionEvent> events = {
        shellCall(R"JSON({"pipeline":[["grep","-rn","TODO","src"],["wc","-l"]]})JSON"),
        shellCall(R"JSON({"sequence":[["cmake","-B","build"],["ctest","--test-dir","build"]]})JSON")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 2);
    if (recs.size() == 2) {
      CHECK(recs[0].fact == "ran the command: grep -rn TODO src | wc -l");
      CHECK(recs[1].fact ==
            "ran the command: cmake -B build && ctest --test-dir build");
      CHECK(recs[0].confidence == nexus::kExtractConfidenceStructured);
    }
  }
  // 1d. STRUCTURED — the file tools' path/pattern members ✓.
  {
    const std::vector<SessionEvent> events = {
        toolCall("read_file", esc(R"JSON({"path":"src/agent.cpp"})JSON")),
        toolCall("write_file", esc(R"JSON({"path":"src/agent.cpp","content":"x"})JSON")),
        toolCall("edit_file", esc(R"JSON({"path":"src/agent.cpp","old_string":"a","new_string":"b"})JSON")),
        toolCall("glob", esc(R"JSON({"pattern":"src/**/*.h"})JSON")),
        toolCall("grep", esc(R"JSON({"pattern":"refreshMemorySystemBlock"})JSON"))};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 5);
    if (recs.size() == 5) {
      CHECK(recs[0].fact == "read the file: src/agent.cpp");
      CHECK(recs[1].fact == "wrote the file: src/agent.cpp");
      CHECK(recs[2].fact == "edited the file: src/agent.cpp");
      CHECK(recs[3].fact == "searched files matching: src/**/*.h");
      CHECK(recs[4].fact == "searched for: refreshMemorySystemBlock");
    }
  }
  // 1e. DEDUP — identical calls collapse to ONE record ✓.
  {
    const std::vector<SessionEvent> events = {
        shellCall(R"JSON({"bin":"cmake","args":["--build","build"]})JSON"),
        shellCall(R"JSON({"bin":"cmake","args":["--build","build"]})JSON")};
    CHECK(nexus::extractFacts(events).size() == 1);
  }
  // 1f. THE REFUSED LEGACY SHAPE — `command` emits NOTHING ✓ (the tool
  //     refuses it ✓ — the call never ran ✓).
  {
    const std::vector<SessionEvent> events = {
        shellCall(R"JSON({"command":"cmake --build build"})JSON")};
    CHECK(nexus::extractFacts(events).empty());
  }
  // 1g. AN UNMINED TOOL emits nothing ✓; a MALFORMED arguments payload
  //     skips its event ✓ while the rest of the span still mines ✓.
  {
    const std::vector<SessionEvent> events = {
        toolCall("todo", esc(R"JSON({"items":[]})JSON")),
        SessionEvent{1, "tool/call",
                     "{\"name\":\"shell\",\"arguments\":\"not json\"}", 0},
        shellCall(R"JSON({"bin":"ls"})JSON")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) CHECK(recs[0].fact == "ran the command: ls");
  }
  // 2. PROSE — the decision signal ✓ (the containing clause is the fact ✓).
  {
    const std::vector<SessionEvent> events = {
        msgEvent("assistant/message",
                 "We decided to keep the gate in scripts/loadtest because "
                 "the store owns the history.")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) {
      CHECK(recs[0].fact ==
            "We decided to keep the gate in scripts/loadtest because the "
            "store owns the history");
      CHECK(recs[0].confidence == nexus::kExtractConfidenceProse);
    }
  }
  // 2b. PROSE — the operator-constraint signal ✓ (a user/message ✓).
  {
    const std::vector<SessionEvent> events = {
        msgEvent("user/message",
                 "The operator requires every commit to pass the full gate.")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) {
      CHECK(recs[0].fact ==
            "The operator requires every commit to pass the full gate");
      CHECK(recs[0].confidence == nexus::kExtractConfidenceProse);
    }
  }
  // 2c. PROSE — a value-internal '.' is NOT a clause boundary ✓ (the fact
  //     keeps the full path ✓ — never a garbled partial ✓).
  {
    const std::vector<SessionEvent> events = {
        msgEvent("assistant/message",
                 "We decided the cache lives in /var/cache/nexus.db and "
                 "persists restarts.")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) {
      CHECK(recs[0].fact.find("/var/cache/nexus.db") != std::string::npos);
      CHECK(recs[0].fact.find("persists restarts") != std::string::npos);
    }
  }
  // 2d. PROSE — an explicit blocked signal sets the status ✓ (never
  //     inferred ✓ — the default stays open ✓).
  {
    const std::vector<SessionEvent> events = {
        msgEvent("assistant/message",
                 "We decided to freeze the merge — the deploy is blocked on "
                 "the cache migration.")};
    const auto recs = nexus::extractFacts(events);
    CHECK(recs.size() == 1);
    if (recs.size() == 1) CHECK(recs[0].status == "blocked");
  }
  // 2e. PROSE DEDUP — the same clause in two events emits ONCE ✓.
  {
    const std::vector<SessionEvent> events = {
        msgEvent("user/message", "Always run ctest before a commit."),
        msgEvent("assistant/message", "Always run ctest before a commit.")};
    CHECK(nexus::extractFacts(events).size() == 1);
  }
  // 3. REASONING — the `reasoning` member's signal clause emits at the
  //    reasoning confidence ✓; the content stays a separate tier ✓.
  {
    SessionEvent ev;
    ev.type = "assistant/message";
    ev.data =
        "{\"message\":{\"role\":\"assistant\",\"content\":\"done\"},"
        "\"reasoning\":\"It turned out the fake server must bind before the "
        "client dials.\"}";
    const auto recs = nexus::extractFacts({ev});
    CHECK(recs.size() == 1);
    if (recs.size() == 1) {
      CHECK(recs[0].fact ==
            "It turned out the fake server must bind before the client dials");
      CHECK(recs[0].confidence == nexus::kExtractConfidenceReasoning);
    }
  }
  // 4. AMBIGUITY — a span with no structure and no signal emits NOTHING ✓
  //    (the precision promise ✓).
  {
    const std::vector<SessionEvent> events = {
        msgEvent("assistant/message", "The tests passed and the build is green."),
        toolCall("todo", esc(R"JSON({"items":[{"text":"step"}]})JSON"))};
    CHECK(nexus::extractFacts(events).empty());
  }
  // 5. TOOL RESULTS ARE NOT A SOURCE ✓ — a result carrying a signal
  //    phrase emits nothing ✓.
  {
    SessionEvent ev;
    ev.type = "tool/result";
    ev.data = "{\"message\":{\"name\":\"shell\",\"content\":\"we decided "
              "to use ninja\"}}";
    CHECK(nexus::extractFacts({ev}).empty());
  }
  // 6. EMPTY INPUT → EMPTY ✓.
  CHECK(nexus::extractFacts({}).empty());

  if (failures == 0) std::printf("memory_extract: all passed\n");
  return failures == 0 ? 0 : 1;
}

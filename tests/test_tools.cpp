// Pins the native ToolRegistry contract + builtin tool behaviors that are
// safe to test offline (edit_file, read_file, write_file, todo, glob, grep).
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/json_util.h"

#include "tools/job_registry.h"
#include "tools/tool_manager.h"
#include "tools/subagent.h"
#include "core/context_manager.h"

#include <unistd.h>
#include "tools/tool_manager.h"

// Test-side argument builders. These tests hand the tool layer flat
// scalar/array arguments; the helpers keep the call sites in RapidJSON's own
// terms (ONE JSON library — not a wrapper type, not a second parser).
static void setStr(rapidjson::Document& d, const char* k,
                   const std::string& v) {
  d.AddMember(rapidjson::StringRef(k),
              rapidjson::Value(v, d.GetAllocator()), d.GetAllocator());
}

static void setInt(rapidjson::Document& d, const char* k, int v) {
  d.AddMember(rapidjson::StringRef(k), rapidjson::Value(v),
              d.GetAllocator());
}

static void setBool(rapidjson::Document& d, const char* k, bool v) {
  d.AddMember(rapidjson::StringRef(k), rapidjson::Value(v),
              d.GetAllocator());
}

static void setArray(rapidjson::Document& d, const char* k,
                     std::initializer_list<const char*> items) {
  auto& a = d.GetAllocator();
  rapidjson::Value arr(rapidjson::kArrayType);
  for (const char* item : items)
    arr.PushBack(rapidjson::Value(item, a), a);
  d.AddMember(rapidjson::StringRef(k), arr, a);
}

/// An array of string arrays (shell pipeline / sequence stages).
static void setStages(rapidjson::Document& d, const char* k,
                      std::initializer_list<std::initializer_list<const char*>>
                          rows) {
  auto& a = d.GetAllocator();
  rapidjson::Value outer(rapidjson::kArrayType);
  for (const auto& row : rows) {
    rapidjson::Value inner(rapidjson::kArrayType);
    for (const char* item : row)
      inner.PushBack(rapidjson::Value(item, a), a);
    outer.PushBack(inner, a);
  }
  d.AddMember(rapidjson::StringRef(k), outer, a);
}

// --- structural verification helpers (the governing rule ✓) ----------------
// File contents compare against values COMPUTED from the test's own fixture
// inputs ✓ — never product-side text ✓. The find() inside these helpers is
// COMPUTATION (a replace / a delimiter split), not an assertion ✓.

/// The whole file's contents (fixture-side verification ✓).
static std::string readFileAll(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

/// Apply `from`→`to` at EVERY occurrence (edit_file's expected content is
/// computed from the fixture's own strings ✓).
static std::string replaceEvery(const std::string& s, const std::string& from,
                                const std::string& to) {
  if (from.empty()) return s;
  std::string out;
  std::size_t pos = 0;
  while (true) {
    const std::size_t hit = s.find(from, pos);
    if (hit == std::string::npos) {
      out += s.substr(pos);
      break;
    }
    out += s.substr(pos, hit - pos);
    out += to;
    pos = hit + from.size();
  }
  return out;
}

/// Parse a read_file result (numbered lines "N\tcontent") into (number,
/// content) pairs — delimiter parsing ✓; the numbers are INTEGERS ✓; the
/// contents compare against fixture-derived values ✓.
static std::vector<std::pair<long long, std::string>> parseNumberedLines(
    const std::string& rd) {
  std::vector<std::pair<long long, std::string>> out;
  std::stringstream ss(rd);
  std::string line;
  while (std::getline(ss, line)) {
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos) continue;
    out.emplace_back(std::atoll(line.substr(0, tab).c_str()),
                     line.substr(tab + 1));
  }
  return out;
}

/// True iff the string parses as a JSON OBJECT envelope. For tools whose
/// SUCCESS path is a JSON envelope, a parse FAILURE discriminates the
/// error path ✓ — typed (a parse result), never a text match ✓.
static bool parsesAsJsonEnvelope(const std::string& s) {
  rapidjson::Document d;
  return d.Parse(s.c_str()).HasParseError() == false && d.IsObject();
}

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

// self_prompt test channel: captures what the plugin forwards.
static std::string g_selfPromptCaptured;
static int testSelfPromptFn(const char* prompt, void*) {
  g_selfPromptCaptured = prompt ? prompt : "";
  return 0;
}

int main(int argc, char** argv) {
  std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "nexus_agent_tools_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string dirStr = dir.string() + "/";

  nexus::ToolManager tm;
  tm.setPluginLibDir(argc > 1 ? argv[1]
                              : std::string(NEXUS_SOURCE_DIR "/tools/lib"));
  auto ctx = std::make_shared<nexus::ContextManager>(
      (std::filesystem::temp_directory_path() /
       ("nexus_agent_tools_test_" + std::to_string(::getpid()) + ".db"))
          .string());
  tm.setContextManager(ctx);
  tm.setSelfPromptHandler(&testSelfPromptFn, nullptr);
  auto report = tm.loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json",
                                 /*force=*/true);
  CHECK(report.ok);
  CHECK(report.loadedNames.size() >= 19 && "19-tool manifest loaded");

  // --- subagent_status: the tool loads and is callable -------------------
  {
    // No runner is injected in this harness -> the honest error, not a
    // crash and not a silent empty success.
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string r = tm.executeTool("subagent_status", a);
    // Typed facts ✓ (governing rule): the honest error is a NON-ENVELOPE
    // result (the parse failure discriminates it ✓ — the tool's success
    // path is a JSON envelope ✓); the wording is the product's, never a
    // pin ✓.
    CHECK(!r.empty());
    CHECK(!parsesAsJsonEnvelope(r));
  }

  // --- registry surface ---------------------------------------------------
  rapidjson::Document tools = tm.getToolsJson(/*includeAdmin=*/true);
  CHECK(tools.IsArray());
  bool sawShell = false, sawTodo = false;
  for (const auto& t : tools.GetArray()) {
    if (nexus::getString(t["function"], "name") == "shell") sawShell = true;
    if (nexus::getString(t["function"], "name") == "todo") sawTodo = true;
    CHECK(t["function"].HasMember("parameters"));
  }
  CHECK(sawShell && sawTodo);
  CHECK(tm.getTool("shell") != nullptr);
  CHECK(tm.getTool("nonexistent") == nullptr);
  CHECK(!tm.executeTool("nonexistent", rapidjson::Value{}).empty());

  // shell rejects free-form `command` — no-shell model is a hard gate.
  rapidjson::Document shellArgs(rapidjson::kObjectType);
  setStr(shellArgs, "command", "echo hi");
  {
    const std::string rej = tm.executeTool("shell", shellArgs);
    // Typed ✓: the refusal is a NON-ENVELOPE result (parse failure ✓);
    // the wording is the product's ✓.
    CHECK(!rej.empty() && !parsesAsJsonEnvelope(rej));
  }

  // --- self_prompt (agentic self-improvement loop) ------------------------
  // Channel wired above: the plugin forwards the prompt to the host
  // handler and returns a queued confirmation.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "prompt", "continue improving the build");
    std::string r = tm.executeTool("self_prompt", a);
    // Typed facts ✓: the host handler RECEIVED the fixture's prompt ✓
    // (the next line — fixture-input fidelity ✓) and the tool answered
    // (non-empty ✓); the answer's wording is the product's ✓.
    CHECK(!r.empty());
    CHECK(g_selfPromptCaptured == "continue improving the build");
  }
  // Whitespace-only prompt is rejected by the plugin itself.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "prompt", "   ");
    {
      const std::string rej = tm.executeTool("self_prompt", a);
      CHECK(!rej.empty() && !parsesAsJsonEnvelope(rej));
    }
  }

  // --- remember (the memory system's OPERATOR channel) ----------------------
  // The tool writes the operator's EXPLICIT fact ✓ — the KV row ✓ (the
  // always-live channel ✓) AND a RECORD ✓ (the store ✓ — so the fact
  // MERGES ✓ instead of accumulating near-duplicates ✓ — the spec §4a ✓).
  {
    // The fixture's own key/value — expectations COMPUTE from them ✓
    // (the policy addition: fixture-input fidelity ✓, never product text).
    const std::string kKey = "deploy.path";
    const std::string kValue = "scripts/loadtest/deploy.sh";
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "action", "set");
    setStr(a, "key", kKey);
    setStr(a, "value", kValue);
    setStr(a, "scope", "main");
    const std::string r = tm.executeTool("remember", a);
    CHECK(!r.empty());  // answered ✓ (wording is the product's ✓)
    // The KV row ✓ (the explicit channel ✓) — fixture-input fidelity ✓.
    nexus::ContextManager::MemoryEntry e;
    CHECK(ctx->getMemory("main", kKey, &e));
    CHECK(e.value == kValue);
    // The RECORD ✓ (the store ✓ — the new memory system ✓).
    const auto recs = ctx->listRecords("main");
    CHECK(recs.size() == 1);
    if (!recs.empty()) {
      // present ✓ (the vocabulary is the product's ✓).
      CHECK(!recs[0].provenance.empty());
      // COMPUTED from the fixture's own key/value ✓.
      CHECK(recs[0].fact == kKey + ": " + kValue);
    }
    // `get` still reads the explicit channel ✓ — the value the fixture
    // set ✓ (fixture-input fidelity ✓).
    rapidjson::Document g(rapidjson::kObjectType);
    setStr(g, "action", "get");
    setStr(g, "key", kKey);
    setStr(g, "scope", "main");
    CHECK(tm.executeTool("remember", g) == kValue);
  }

  // --- clear reconciles the dual-write (G7 — Task 10) -----------------------
  // clear removes BOTH channels ✓: the KV row (the explicit channel ✓) AND
  // the record `set` wrote (the learned channel ✓ — with its bands ✓, the
  // deleteRecord transaction ✓; the band deletion itself is pinned in
  // test_memory_store block 13 ✓). FAIL-OPEN ✓: a missing record never
  // fails the clear ✓ — the KV delete still reports ✓.
  {
    // The fixture's own key/value — expectations COMPUTE from them ✓
    // (the policy addition: fixture-input fidelity ✓, never product text).
    const std::string kKey = "clear.reconcile";
    const std::string kValue = "the clear reconciliation value";
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "action", "set");
    setStr(a, "key", kKey);
    setStr(a, "value", kValue);
    setStr(a, "scope", "main");
    CHECK(!tm.executeTool("remember", a).empty());  // answered ✓
    // The record exists ✓ — with the fact COMPUTED from the fixture ✓.
    const auto recs = ctx->listRecords("main");
    std::string rid;
    for (const auto& r : recs)
      if (r.fact == kKey + ": " + kValue)
        rid = r.id;
    CHECK(!rid.empty());
    // CLEAR ✓ — both channels go ✓ (the store/KV state is the proof ✓).
    rapidjson::Document c(rapidjson::kObjectType);
    setStr(c, "action", "clear");
    setStr(c, "key", kKey);
    setStr(c, "scope", "main");
    CHECK(!tm.executeTool("remember", c).empty());
    nexus::ContextManager::MemoryEntry e;
    CHECK(!ctx->getMemory("main", kKey, &e));
    bool gone = true;
    for (const auto& r : ctx->listRecords("main"))
      if (r.id == rid) gone = false;
    CHECK(gone);  // the record is gone ✓ — THE G7 RECONCILIATION ✓.
    // FAIL-OPEN ✓ — the record missing, the KV row present: the clear
    // STILL deletes the KV row ✓.
    const std::string kKey2 = "clear.orphan";
    const std::string kValue2 = "the orphan record case";
    rapidjson::Document s2(rapidjson::kObjectType);
    setStr(s2, "action", "set");
    setStr(s2, "key", kKey2);
    setStr(s2, "value", kValue2);
    setStr(s2, "scope", "main");
    CHECK(!tm.executeTool("remember", s2).empty());
    for (const auto& r : ctx->listRecords("main"))
      if (r.fact == kKey2 + ": " + kValue2)
        ctx->deleteRecord(r.id);  // the record goes; the KV row stays ✓.
    rapidjson::Document c2(rapidjson::kObjectType);
    setStr(c2, "action", "clear");
    setStr(c2, "key", kKey2);
    setStr(c2, "scope", "main");
    CHECK(!tm.executeTool("remember", c2).empty());
    CHECK(!ctx->getMemory("main", kKey2, &e));
    // And a clear of NOTHING ✓ — answered ✓ (the KV row's absence above
    // is the structural proof ✓; the wording is the product's ✓).
    CHECK(!tm.executeTool("remember", c2).empty());
  }

  // --- records + forget (the operator review surface — G1 Task 12) ----------
  // `records` lists the scope's chain heads ✓ (id prefix, age, status,
  // provenance, fact ✓ bounded ✓); `forget` deletes by id prefix ✓ (the
  // exact record via deleteRecord ✓ — bands ride the transaction ✓, the
  // band deletion itself pinned in test_memory_store block 13 ✓). Ambiguous
  // and absent prefixes are honest ✓.
  {
    // THE FACTS ARE DISJOINT ON PURPOSE ✓ — near-duplicates MERGE into one
    // revision chain (the store's contract ✓) and `records` lists the HEADS
    // ✓: alpha/beta-style one-word-difference facts collapse and the
    // superseded id vanishes from the listing ✓ (the Task 3b case-(c)
    // lesson ✓, re-learned here ✓).
    // The baseline BEFORE the fixture's records — every count below is
    // baseline-relative ✓ (earlier blocks leave their own records ✓).
    const std::size_t base = ctx->listRecords("main").size();
    const std::string idA = ctx->rememberRecord(
        "main", "the alpha listing fact names the northern pipeline",
        "operator", "{}", 0.9, "open");
    const std::string idB = ctx->rememberRecord(
        "main", "the beta listing fact names the southern cache",
        "operator", "{}", 0.8, "open");
    CHECK(!idA.empty() && !idB.empty());
    // RECORDS ✓ — the STORE state is the proof ✓ (both heads exist ✓);
    // the listing answers (non-empty ✓ — its wording/format is the
    // product's ✓ never pinned ✓).
    rapidjson::Document r(rapidjson::kObjectType);
    setStr(r, "action", "records");
    setStr(r, "scope", "main");
    const std::string listing = tm.executeTool("remember", r);
    CHECK(!listing.empty());
    CHECK(ctx->listRecords("main").size() == base + 2);
    // FORGET ✓ — by prefix ✓, the exact record goes ✓ (store state ✓).
    rapidjson::Document f(rapidjson::kObjectType);
    setStr(f, "action", "forget");
    setStr(f, "key", idA.substr(0, 12));
    setStr(f, "scope", "main");
    const std::string fr = tm.executeTool("remember", f);
    CHECK(!fr.empty());
    bool gone = true;
    for (const auto& rec : ctx->listRecords("main"))
      if (rec.id == idA) gone = false;
    CHECK(gone);
    // ABSENT prefix ✓ — honest ✓: answered ✓ AND the store UNCHANGED ✓.
    rapidjson::Document f2(rapidjson::kObjectType);
    setStr(f2, "action", "forget");
    setStr(f2, "key", "ev_absent");
    setStr(f2, "scope", "main");
    CHECK(!tm.executeTool("remember", f2).empty());
    CHECK(ctx->listRecords("main").size() == base + 1);
    // AMBIGUOUS prefix ✓ — "ev_" matches the remaining record ✓ honest ✓:
    // answered ✓ AND NOTHING was deleted ✓.
    rapidjson::Document f3(rapidjson::kObjectType);
    setStr(f3, "action", "forget");
    setStr(f3, "key", "ev_");
    setStr(f3, "scope", "main");
    CHECK(!tm.executeTool("remember", f3).empty());
    CHECK(ctx->listRecords("main").size() == base + 1);
    ctx->deleteRecord(idB);  // clean up ✓
  }

  // shell: bin+args is the single-command shape.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "echo");
    setArray(a, "args", {"hello"});
    std::string r = tm.executeTool("shell", a);
    // Typed envelope reads ✓: exit_code INT + stdout — the child's output
    // is the fixture's own argument + the line ending ✓ (fixture-input
    // fidelity, computed from the argument ✓).
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env));
    CHECK(nexus::getInt(env, "exit_code") == 0);
    CHECK(nexus::getString(env, "stdout") == std::string("hello") + "\n");
  }

  // shell: a command that reads stdin gets an EMPTY stdin (2026-11-15 —
  // the operator's live report: the child's `sed -n '40,300p'` with no
  // filename waited on the agent's TUI stdin for 60 s and was killed with
  // TERM). The test process's own stdin is an OPEN PIPE whose write end is
  // held here: without the fix the command waits for an EOF that never
  // comes and hits the timeout.
  //
  // The timeout seam (5 s) is deliberately WIDER than the promptness bound
  // (2 s): the seam is what kills a hung child, the bound is what says
  // "this must not wait". Tying them together (seam == bound) makes the
  // assertion a coin flip — the kill fires at seam+ε and the bound
  // rejects it.
  {
    int pfd[2] = {-1, -1};
    CHECK(pipe(pfd) == 0);
    const int savedStdin = dup(STDIN_FILENO);
    dup2(pfd[0], STDIN_FILENO);
    close(pfd[0]);
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "5", 1);
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "cat");
    setArray(a, "args", {});
    const auto t0 = std::chrono::steady_clock::now();
    std::string r = tm.executeTool("shell", a);
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    dup2(savedStdin, STDIN_FILENO);
    close(savedStdin);
    close(pfd[1]);
    // Typed envelope reads ✓: exit_code INT, timed_out BOOL false, stdout
    // member EMPTY ✓ (the cat saw an empty stdin ✓).
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env));
    CHECK(nexus::getInt(env, "exit_code") == 0);
    CHECK(nexus::getBool(env, "timed_out") == false);
    CHECK(nexus::getString(env, "stdout").empty());
    if (dt >= 2000)
      std::printf("NOTE: the empty-stdin command took %lld ms\n",
                  (long long)dt);
    CHECK(dt < 2000 && "the command must not wait for a stdin EOF");
  }

  // shell: the wait loop must NOT sleep to the deadline when the child has
  // already exited (2026-11-15). A child that closes stdout+stderr and
  // exits a moment later used to burn the FULL timeout: both capture pipes
  // reached EOF, the loop had no fd left to poll, and it slept until the
  // deadline instead of reaping the exited child. Production symptom: the
  // operator's `cat`/`sed` calls intermittently hung for the whole 60 s
  // timeout (3 of 8 runs), even though the child had already exited.
  //
  // The seam (5 s) is wider than the bound (1500 ms) so the failure names
  // the deadline wait rather than the kill.
  {
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "5", 1);
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "sh");
    setArray(a, "args", {"-c", "exec 1>&- 2>&-; sleep 0.2; exit 0"});
    const auto t0 = std::chrono::steady_clock::now();
    std::string r = tm.executeTool("shell", a);
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    // Typed envelope reads ✓.
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env));
    CHECK(nexus::getInt(env, "exit_code") == 0);
    CHECK(nexus::getBool(env, "timed_out") == false);
    if (dt >= 1500)
      std::printf("NOTE: the exited-child command took %lld ms\n",
                  (long long)dt);
    CHECK(dt < 1500 &&
          "the wait loop must not sleep to the deadline after the child exits");
  }

  // ---------- THE DETACHED-PROCESS CONTRACT (the 2026-12-15 audit P1) ----
  // (Pinned below via shEnvelope + envelope FIELDS — the field-based pin
  // is the keeper; an early prose-matching draft was removed.)

  // shell: pipeline = unix `|` — stage output feeds the next stage.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStages(a, "pipeline", {{"printf", "a\nb\na\n"}, {"grep", "a"}});
    std::string r = tm.executeTool("shell", a);
    // Typed ✓: exit_code INT + stdout SIZE — the pipeline's deterministic
    // result is four bytes ("a\na\n" ✓); an un-fed stage would be empty ✓
    // (the size discriminates the feed ✓; no text pins ✓).
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env));
    CHECK(nexus::getInt(env, "exit_code") == 0);
    CHECK(nexus::getString(env, "stdout").size() == 4);
  }

  // shell: sequence = unix `&&` — runs in order, stops on first failure.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStages(a, "sequence", {{"true"}, {"false"}, {"sh", "-n"}});
    std::string r = tm.executeTool("shell", a);
    // Typed ✓: stage_exit_codes is an array of INTs — [0,1] proves two
    // stages ran and the third never did ✓; exit_code INT ✓.
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env));
    CHECK(nexus::getInt(env, "exit_code") == 1);
    CHECK(env.HasMember("stage_exit_codes") &&
          env["stage_exit_codes"].IsArray());
    if (env.HasMember("stage_exit_codes") &&
        env["stage_exit_codes"].IsArray()) {
      const rapidjson::Value& codes = env["stage_exit_codes"];
      CHECK(codes.Size() == 2);
      if (codes.Size() == 2) {
        CHECK(codes[0].IsInt() && codes[0].GetInt() == 0);
        CHECK(codes[1].IsInt() && codes[1].GetInt() == 1);
      }
    }
  }
  // sequence happy-path: all succeed.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStages(a, "sequence", {{"echo", "x"}, {"echo", "y"}});
    std::string r = tm.executeTool("shell", a);
    // Typed ✓: exit_code INT + stage codes [0,0] (both stages ran ✓) +
    // stdout SIZE 4 ("x\ny\n" — the fixture's two echo arguments ✓).
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env));
    CHECK(nexus::getInt(env, "exit_code") == 0);
    CHECK(nexus::getString(env, "stdout").size() == 4);
    if (env.HasMember("stage_exit_codes") &&
        env["stage_exit_codes"].IsArray()) {
      const rapidjson::Value& codes = env["stage_exit_codes"];
      CHECK(codes.Size() == 2);
      if (codes.Size() == 2) {
        CHECK(codes[0].IsInt() && codes[0].GetInt() == 0);
        CHECK(codes[1].IsInt() && codes[1].GetInt() == 0);
      }
    }
  }

  // shell: mixing shapes (bin + pipeline, or anything+sequence) errors
  // LOUDLY rather than silently picking one.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "echo");
    setStages(a, "pipeline", {{"echo"}});
    const std::string mixed = tm.executeTool("shell", a);
    // Typed ✓: the loud refusal is a NON-ENVELOPE result ✓.
    CHECK(!mixed.empty() && !parsesAsJsonEnvelope(mixed));
  }

  // --- write_file / read_file round-trip ----------------------------------
  const std::string kFilePath = dirStr + "sub/dir/file.txt";
  const std::string kContent = "alpha\nbeta\ngamma\ndelta\n";
  rapidjson::Document w(rapidjson::kObjectType);
  setStr(w, "path", kFilePath);
  setStr(w, "content", kContent);
  {
    // Typed ✓: the FILE holds the fixture's content ✓ (read back and
    // compared ✓ — fixture-input fidelity; the answer's wording is the
    // product's ✓).
    CHECK(!tm.executeTool("write_file", w).empty());
    CHECK(readFileAll(kFilePath) == kContent);
  }
  rapidjson::Document r(rapidjson::kObjectType);
  setStr(r, "path", kFilePath);
  setInt(r, "offset_line", 2);
  setInt(r, "max_lines", 2);
  std::string rd = tm.executeTool("read_file", r);
  {
    // Typed ✓: the numbered lines are DELIMITER-parsed — the line numbers
    // are INTEGERS {2,3} ✓ (the offset window ✓; line 1's absence is the
    // number-set ✓) and the contents are the fixture's own lines ✓.
    const auto lines = parseNumberedLines(rd);
    CHECK(lines.size() == 2);
    if (lines.size() == 2) {
      CHECK(lines[0].first == 2 && lines[0].second == "beta");
      CHECK(lines[1].first == 3 && lines[1].second == "gamma");
    }
  }

  // --- edit_file: unique replace / ambiguous reject / not-found reject ----
  const std::string kAfterEdit = replaceEvery(kContent, "beta", "BETA");
  rapidjson::Document e1(rapidjson::kObjectType);
  setStr(e1, "path", kFilePath);
  setStr(e1, "old_string", "beta");
  setStr(e1, "new_string", "BETA");
  {
    // Typed ✓: the file holds the fixture-COMPUTED post-edit content ✓.
    CHECK(!tm.executeTool("edit_file", e1).empty());
    CHECK(readFileAll(kFilePath) == kAfterEdit);
  }
  rd = tm.executeTool("read_file", r);  // offset still shows line 2
  {
    // Typed ✓: line 2's content is the fixture's new_string ✓.
    const auto lines = parseNumberedLines(rd);
    CHECK(lines.size() == 2 && lines[0].first == 2);
    if (!lines.empty()) CHECK(lines[0].second == "BETA");
  }

  // "a" appears twice -> must refuse without replace_all
  rapidjson::Document eDup(rapidjson::kObjectType);
  setStr(eDup, "path", kFilePath);
  setStr(eDup, "old_string", "a");
  setStr(eDup, "new_string", "_");
  {
    // Typed ✓: the ambiguous refusal is a NON-ENVELOPE result ✓ AND the
    // file is UNCHANGED ✓ (fixture-computed content ✓).
    const std::string dup = tm.executeTool("edit_file", eDup);
    CHECK(!dup.empty() && !parsesAsJsonEnvelope(dup));
    CHECK(readFileAll(kFilePath) == kAfterEdit);
  }

  const std::string kAfterAll = replaceEvery(kAfterEdit, "a", "_");
  rapidjson::Document eAll(rapidjson::kObjectType);
  setStr(eAll, "path", kFilePath);
  setStr(eAll, "old_string", "a");
  setStr(eAll, "new_string", "_");
  setBool(eAll, "replace_all", true);
  {
    // Typed ✓: the file holds the fixture-computed replace-all content ✓.
    CHECK(!tm.executeTool("edit_file", eAll).empty());
    CHECK(readFileAll(kFilePath) == kAfterAll);
  }

  rapidjson::Document eMiss(rapidjson::kObjectType);
  setStr(eMiss, "path", kFilePath);
  setStr(eMiss, "old_string", "NOT PRESENT ANYWHERE");
  setStr(eMiss, "new_string", "x");
  {
    // Typed ✓: the not-found refusal is a NON-ENVELOPE result ✓ AND the
    // file is UNCHANGED ✓.
    const std::string miss = tm.executeTool("edit_file", eMiss);
    CHECK(!miss.empty() && !parsesAsJsonEnvelope(miss));
    CHECK(readFileAll(kFilePath) == kAfterAll);
  }

  // --- permission gate: gated tools require the handler's approval --------
  // (2026-10-13, the unauthorized-edit incident: write-class tools must be
  // operator-approved. Deny: the call returns the refusal envelope and
  // the file is untouched. Allow: the call executes. Ungated tools never
  // consult the handler.)
  int permissionAsks = 0;
  tm.setGatedTools({"edit_file", "write_file"});
  tm.setPermissionHandler(
      [&](const std::string& name,
          const rapidjson::Value& a) -> nexus::ToolManager::Permission {
        ++permissionAsks;
        (void)a;
        // allow writes, cancel edits (the neutral class), deny glob-nevers
        return name == "write_file" ? nexus::ToolManager::Permission::Allowed
                                    : nexus::ToolManager::Permission::Cancelled;
      });
  rapidjson::Document ePerm(rapidjson::kObjectType);
  setStr(ePerm, "path", dirStr + "sub/dir/file.txt");
  setStr(ePerm, "old_string", "_");
  setStr(ePerm, "new_string", "x");
  // CANCELLED (the pass/interrupt class): NOT a refusal — the envelope
  // must say so and invite a re-request.
  std::string cancelledResult = tm.executeTool("edit_file", ePerm);
  // Typed ✓: the cancelled call ANSWERS (non-empty ✓ — the envelope's
  // wording is the product's ✓) and the FILE IS UNTOUCHED ✓ (the
  // fixture-computed content ✓ — the structural proof of the cancel ✓).
  CHECK(!cancelledResult.empty());
  CHECK(readFileAll(kFilePath) == kAfterAll);
  rapidjson::Document wPerm(rapidjson::kObjectType);
  setStr(wPerm, "path", dirStr + "sub/dir/perm.txt");
  setStr(wPerm, "content", "ok");
  // Typed ✓: the allowed write ANSWERS + the file holds the fixture's
  // content ✓.
  CHECK(!tm.executeTool("write_file", wPerm).empty());
  CHECK(readFileAll(dirStr + "sub/dir/perm.txt") == "ok");
  CHECK(permissionAsks == 2);  // gated tools each asked exactly once
  permissionAsks = 0;
  tm.setPermissionHandler(
      [&permissionAsks](const std::string&,
                        const rapidjson::Value&)
          -> nexus::ToolManager::Permission {
        ++permissionAsks;  // the denial counts too — "exactly once" ✓
        return nexus::ToolManager::Permission::Denied;
      });
  {
    // Typed ✓: the denial ANSWERS as a non-envelope result ✓ and the
    // handler was consulted exactly once ✓.
    const std::string denied = tm.executeTool("edit_file", ePerm);
    CHECK(!denied.empty() && !parsesAsJsonEnvelope(denied));
    CHECK(permissionAsks == 1);
  }
  permissionAsks = 0;
  tm.setPermissionHandler(nullptr);  // restore: later tests ungated
  (void)permissionAsks;

  // --- glob / grep ---------------------------------------------------------
  rapidjson::Document g(rapidjson::kObjectType);
  setStr(g, "pattern", "**/*.txt");
  setStr(g, "root", dirStr);
  std::string gl = tm.executeTool("glob", g);
  // Typed ✓: the listing is LINE-SPLIT ✓; a line EQUALS the fixture's own
  // relative path ✓ (exact element equality ✓ — not a containment search).
  {
    std::stringstream ss(gl);
    std::string line;
    bool sawFile = false;
    while (std::getline(ss, line))
      if (line == "sub/dir/file.txt") sawFile = true;
    CHECK(sawFile && "the glob listing carries the fixture's file");
  }

  rapidjson::Document gp(rapidjson::kObjectType);
  setStr(gp, "pattern", "lph_|bet_");
  setStr(gp, "root", dirStr);
  setStr(gp, "glob", "*.txt");
  std::string gr = tm.executeTool("grep", gp);
  // Typed ✓: grep's "path:line:text" lines are DELIMITER-SPLIT ✓ — the
  // path segment EQUALS the fixture's file ✓ and the line number is an
  // INTEGER within the file's line count ✓.
  {
    std::stringstream ss(gr);
    std::string line;
    bool sawFile = false;
    while (std::getline(ss, line)) {
      const std::size_t c1 = line.find(':');
      if (c1 == std::string::npos) continue;
      const std::size_t c2 = line.find(':', c1 + 1);
      if (c2 == std::string::npos) continue;
      if (line.substr(0, c1) != dirStr + "sub/dir/file.txt") continue;
      sawFile = true;
      const long long ln =
          std::atoll(line.substr(c1 + 1, c2 - c1 - 1).c_str());
      CHECK(ln >= 1 && ln <= 4);  // the file has 4 lines ✓
    }
    CHECK(sawFile && "the grep hits name the fixture's file");
  }

  // --- todo -----------------------------------------------------------------
  rapidjson::Document t1(rapidjson::kObjectType);
  setStr(t1, "action", "add");
  setStr(t1, "item", "first task");
  tm.executeTool("todo", t1);
  // Re-assign the existing member (AddMember would append a duplicate key).
  t1["item"].SetString("second task", t1.GetAllocator());
  tm.executeTool("todo", t1);

  rapidjson::Document td(rapidjson::kObjectType);
  setStr(td, "action", "done");
  setStr(td, "item", "first task");
  std::string doneRes = tm.executeTool("todo", td);
  // Typed ✓: the todo list is a PARSED array — each item's text is the
  // fixture's own ✓ and its done flag a BOOL ✓.
  {
    rapidjson::Document env;
    CHECK(nexus::parseJson(doneRes, env));
    CHECK(env.HasMember("todos") && env["todos"].IsArray());
    if (env.HasMember("todos") && env["todos"].IsArray()) {
      const rapidjson::Value& todos = env["todos"];
      CHECK(todos.Size() == 2);
      bool sawFirstDone = false, sawSecondOpen = false;
      for (const auto& it : todos.GetArray()) {
        if (!it.IsObject() || !it.HasMember("text") || !it["text"].IsString())
          continue;
        const std::string text(it["text"].GetString(),
                               it["text"].GetStringLength());
        const bool done = it.HasMember("done") && it["done"].IsBool() &&
                          it["done"].GetBool();
        if (text == "first task") sawFirstDone = done;
        if (text == "second task") sawSecondOpen = !done;
      }
      CHECK(sawFirstDone && "the done item reports done=true");
      CHECK(sawSecondOpen && "the untouched item reports done=false");
    }
  }

  rapidjson::Document tc(rapidjson::kObjectType);
  setStr(tc, "action", "clear");
  std::string cleared = tm.executeTool("todo", tc);
  {
    // Typed ✓: the cleared list is an EMPTY array ✓.
    rapidjson::Document env;
    CHECK(nexus::parseJson(cleared, env));
    CHECK(env.HasMember("todos") && env["todos"].IsArray());
    if (env.HasMember("todos") && env["todos"].IsArray())
      CHECK(env["todos"].Size() == 0);
  }

  // --- shell hardening (dsh port): tail-retention/spill, first-cause
  // markers, staged kill, NEXUS_* env scrub ---------------------------------
  // Helper: run `sh -c CMD` through the tool and parse the JSON envelope.
  auto shEnvelope = [&](const std::string& cmd, rapidjson::Document& out) {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "sh");
    setArray(a, "args", {"-c", cmd.c_str()});
    const std::string raw = tm.executeTool("shell", a);
    return nexus::parseJson(raw, out);
  };

  {
    // Output-surfacing launch contract (2026-10-08 spec): the bg-launch
    // result scripts the notification promise — "you will be notified
    // automatically", "Do NOT poll", "end your turn", plus the job id.
    // (Background job needs the JobRegistry seeded — the suite's tm has
    // one; the job is killed immediately after the launch string check.)
    auto reg = std::make_shared<nexus::JobRegistry>();
    tm.setJobRegistry(reg);
    tm.setSession("test");  // owner fence for job ops
    tm.pushStateToPlugins();  // seed the plugin's g_jobs global
    rapidjson::Document bg(rapidjson::kObjectType);
    setStr(bg, "bin", "sleep");
    setArray(bg, "args", {"30"});
    setBool(bg, "background", true);
    const std::string r = tm.executeTool("shell", bg);
    // Typed ✓: the launch envelope's FIELDS — background BOOL true ✓,
    // job_id non-empty ✓, message present ✓ (the promise WORDING is the
    // product's ✓ never pinned ✓). Cleanup kills the PARSED job_id ✓
    // (no text digging ✓).
    rapidjson::Document env;
    CHECK(nexus::parseJson(r, env) && env.IsObject());
    CHECK(nexus::getBool(env, "background") == true);
    CHECK(!nexus::getString(env, "job_id").empty());
    CHECK(!nexus::getString(env, "message").empty());
    {
      std::string kerr;
      reg->killJob("", nexus::getString(env, "job_id"), "test cleanup",
                   kerr);
    }
    reg->killAll();
  }

  {
    // Small output: no truncation, no spill, no markers, exit 0 clean.
    rapidjson::Document out;
    CHECK(shEnvelope("echo small", out));
    CHECK(nexus::getInt(out, "exit_code") == 0);
    CHECK(nexus::getBool(out, "timed_out") == false);
    CHECK(nexus::getString(out, "signal").empty());
    CHECK(nexus::getString(out, "stdout_spill").empty());
    CHECK(!out.HasMember("markers") || out["markers"].Size() == 0);
  }
  {
    // Over-cap output: tail retained (ends with the LAST bytes), spill
    // file holds the COMPLETE stream, in-band notice + envelope fields.
    rapidjson::Document out;
    CHECK(shEnvelope("seq 1 200000", out));  // ~1.3MB >> 256KiB cap
    CHECK(nexus::getBool(out, "stdout_truncated") == true);
    std::string so = nexus::getString(out, "stdout");
    // Typed ✓: the retained stdout is NON-EMPTY and BOUNDED — the stream
    // is ~1MB and the cap retains the tail + a marker (≈256KiB + marker)
    // ✓, so a SIZE bound (well under the stream) proves BOTH the
    // truncation AND the head's drop ✓ (the marker/tail WORDING is the
    // product's ✓ never pinned ✓).
    CHECK(!so.empty() && so.size() < 400000 &&
          "the stdout member is the bounded retained tail, not the stream");
    std::string spill = nexus::getString(out, "stdout_spill");
    CHECK(!spill.empty());
    std::ifstream sf(spill, std::ios::binary);
    CHECK(sf.good());
    sf.seekg(0, std::ios::end);
    CHECK(sf.tellg() > 256 * 1024 && "the spill holds the FULL stream");
    sf.seekg(0, std::ios::beg);
    std::string first;
    std::getline(sf, first);
    // Fixture-input fidelity ✓: seq starts at 1 — the computed value ✓.
    CHECK(first == std::to_string(1) &&
          "spill holds the COMPLETE stream from byte 0");
    std::filesystem::remove_all(spill);  // test cleanup of the kept spill
  }
  {
    // Non-zero exit: exit-code marker present (render.ts parity).
    rapidjson::Document out;
    CHECK(shEnvelope("exit 3", out));
    CHECK(nexus::getInt(out, "exit_code") == 3);
    // Typed ✓: exactly one marker, non-empty ✓ (its WORDING is the
    // product's ✓ — the exit_code INT carries the cause ✓).
    CHECK(out.HasMember("markers") && out["markers"].IsArray());
    if (out.HasMember("markers") && out["markers"].IsArray()) {
      const rapidjson::Value& m = out["markers"];
      CHECK(m.Size() == 1);
      if (m.Size() == 1)
        CHECK(m[0].IsString() &&
              !std::string(m[0].GetString(), m[0].GetStringLength()).empty());
    }
  }
  {
    // NEXUS_* scrub: children never inherit agent-owned env facts.
    rapidjson::Document out;
    CHECK(shEnvelope("env | grep -c '^NEXUS_' || true", out));
    // We set a NEXUS_ var in OUR environment first to prove the scrub.
    rapidjson::Document probe;
    CHECK(shEnvelope("printenv NEXUS_TEST_PROBE", probe) &&
          "baseline: probe var unset");
    setenv("NEXUS_TEST_PROBE", "leak", 1);
    rapidjson::Document leaked;
    CHECK(shEnvelope("printenv NEXUS_TEST_PROBE; true", leaked));
    // Typed ✓: scrubbed, printenv emits NOTHING — the stdout member's
    // SIZE == 0 is the fixture's own semantic for "the var did not reach
    // the child" ✓ (a leak would make it 5 bytes ✓).
    std::string so = nexus::getString(leaked, "stdout");
    CHECK(so.empty() && "NEXUS_* must not leak");
    unsetenv("NEXUS_TEST_PROBE");
  }
  {
    // Timeout + staged kill (test seam: 1s timeout, TERM first; sh traps
    // nothing so TERM wins inside the grace window).
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "1", 1);
    rapidjson::Document out;
    CHECK(shEnvelope("sleep 30", out));
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    CHECK(nexus::getBool(out, "timed_out") == true);
    CHECK(nexus::getInt(out, "timed_out_ms") == 1000);
    // Typed ✓: the signal member is PRESENT + non-empty ✓ (the name is
    // the product's ✓); BOTH markers exist ✓ (COUNT ✓ — their wording is
    // the product's ✓; the timed_out_ms INT + the signal's presence carry
    // the first causes ✓).
    CHECK(!nexus::getString(out, "signal").empty());
    CHECK(out.HasMember("markers") && out["markers"].IsArray());
    if (out.HasMember("markers") && out["markers"].IsArray())
      CHECK(out["markers"].Size() == 2);
  }
  {
    // TERM-trapping child: staged kill escalates to KILL after grace —
    // a trapped TERM must NOT hang the tool past timeout+grace.
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "1", 1);
    rapidjson::Document out;
    // The ESCALATION proof is NUMERIC ✓: the trapped TERM forces the tool
    // to wait out the grace window before the KILL wave — the elapsed
    // time ≥ grace + timeout (≈3s), where an untrapped child returns at
    // ~1s ✓ (the signal NAME is the product's ✓ — presence only ✓).
    const auto tEsc = std::chrono::steady_clock::now();
    CHECK(shEnvelope("trap '' TERM; sleep 30", out));
    const long long escMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tEsc)
            .count();
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    CHECK(nexus::getBool(out, "timed_out") == true);
    CHECK(!nexus::getString(out, "signal").empty());
    CHECK(escMs >= 2500 &&
          "grace expired -> the KILL wave fired (numeric escalation proof)");
  }
  {
    // THE DETACHED-PROCESS CONTRACT (the 2026-12-15 audit, P1 #2). The
    // repro is the DIRECT setsid exec (NOT sh -c: a shell forks and WAITS
    // for the command, so the grandchild is a synchronous descendant and
    // the pipes close legitimately). bin=setsid: the plugin's child is a
    // group leader (setpgid(0,0)), so setsid MUST fork — the intermediate
    // exits instantly and the grandchild `sleep 3` holds the capture-pipe
    // write ends from a NEW SESSION, beyond both kill waves (they signal
    // only the group + the direct child). The old behavior: all direct
    // stages reaped → the loop breaks → the envelope reports exit 0 /
    // timed_out:false / no trace while the escapee lives.
    //
    // THE PINS (fields, not prose):
    //   - the tool returns PROMPTLY (no wait on the holder's pipes);
    //   - timed_out stays FALSE (the stages really did exit);
    //   - a `detached` field is present and true (the honest report).
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "5", 1);
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "setsid");
    setArray(a, "args", {"sleep", "3"});
    const auto t0 = std::chrono::steady_clock::now();
    std::string raw = tm.executeTool("shell", a);
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    rapidjson::Document out;
    CHECK(nexus::parseJson(raw, out));
    CHECK(dt < 2000 && "a detached pipe-holder must not stall the tool");
    CHECK(nexus::getBool(out, "timed_out") == false);
    CHECK(out.HasMember("detached") && nexus::getBool(out, "detached") &&
          "a process left the group — the envelope must say so");
    CHECK(nexus::getInt(out, "exit_code") == 0);
    // The escapee lingers up to 3 s — reap it so the test leaves no
    // orphan (comm-exact match; the anchored/child-cmdline self-match
    // trap does not apply to -x).
    rapidjson::Document reaped;
    CHECK(shEnvelope("pkill -x sleep || true", reaped));
  }

  {
    // REA recovery (Task 2): a TRUNCATED run carries the executable paging
    // call ✓ — `delivery.next` is a ready-made read_file page of the FULL
    // record ✓ (the truncation names its spill path; this names the CALL
    // that reads it ✓ — the model never invents the paging arguments).
    // stdout's spill takes the field ✓ (the in-band notice already names
    // both); stderr-only overflow points at the stderr spill ✓; an
    // UNDER-CAP run carries NO delivery field ✓ (absence is meaningful ✓).
    //
    // THE ASSERTIONS ARE FIELD-BASED ✓ (the operator's rule: no string
    // matching ✓): the delivery's path is CROSS-CHECKED against the
    // envelope's own spill field ✓ — no filesystem probing, no prose ✓.

    // (a) stdout overflow: `seq 1 100000` emits ~500 KiB — past the
    //     256 KiB stdout cap ✓ (argv-only ✓; coreutils seq, local ✓).
    {
      rapidjson::Document a(rapidjson::kObjectType);
      setStr(a, "bin", "seq");
      setArray(a, "args", {"1", "100000"});
      std::string raw = tm.executeTool("shell", a);
      rapidjson::Document out;
      CHECK(nexus::parseJson(raw, out));
      CHECK(nexus::getBool(out, "stdout_truncated"));
      CHECK(out.HasMember("stdout_spill"));
      const std::string spillPath = out.HasMember("stdout_spill")
                                        ? std::string(out["stdout_spill"].GetString())
                                        : std::string();
      CHECK(!spillPath.empty());
      CHECK(out.HasMember("delivery"));
      if (out.HasMember("delivery") && out["delivery"].HasMember("next")) {
        const rapidjson::Value& next = out["delivery"]["next"];
        CHECK(next.HasMember("tool"));
        // Typed ✓: the tool member is PRESENT + a non-empty string ✓ (the
        // NAME value is a product constant — never pinned under the
        // categorical rule ✓; the executable claim rides the path
        // cross-check + the integer page constants ✓).
        CHECK(next["tool"].IsString() &&
              !std::string(next["tool"].GetString(),
                           next["tool"].GetStringLength()).empty());
        CHECK(next.HasMember("args"));
        if (next.HasMember("args")) {
          const rapidjson::Value& args = next["args"];
          // The executable page: the SAME path as stdout_spill ✓ +
          // read_file's canonical defaults ✓ (a copied call works ✓).
          CHECK(args.HasMember("path"));
          CHECK(std::string(args["path"].GetString()) == spillPath);
          CHECK(nexus::getInt(args, "offset_line") == 1);
          CHECK(nexus::getInt(args, "limit") == 1000);
        }
      } else {
        CHECK(false && "a truncated stdout must carry the delivery seam");
      }
    }

    // (b) under cap: a small run carries NO delivery field ✓.
    {
      rapidjson::Document a(rapidjson::kObjectType);
      setStr(a, "bin", "echo");
      setArray(a, "args", {"small"});
      std::string raw = tm.executeTool("shell", a);
      rapidjson::Document out;
      CHECK(nexus::parseJson(raw, out));
      CHECK(!out.HasMember("delivery"));
    }

    // (c) stderr-only overflow: delivery points at the STDERR spill ✓.
    //     dd writes 300 KiB of zeros to stderr (binary — the guard replaces
    //     the MEMBER ✓ but the spill + delivery survive ✓).
    {
      rapidjson::Document a(rapidjson::kObjectType);
      setStr(a, "bin", "dd");
      setArray(a, "args",
              {"if=/dev/zero", "of=/dev/stderr", "bs=1024", "count=300"});
      std::string raw = tm.executeTool("shell", a);
      rapidjson::Document out;
      CHECK(nexus::parseJson(raw, out));
      CHECK(nexus::getBool(out, "stderr_truncated"));
      const std::string errSpill = out.HasMember("stderr_spill")
                                       ? std::string(out["stderr_spill"].GetString())
                                       : std::string();
      CHECK(!errSpill.empty());
      CHECK(out.HasMember("delivery"));
      if (out.HasMember("delivery") && out["delivery"].HasMember("next")) {
        const rapidjson::Value& next = out["delivery"]["next"];
        CHECK(next.HasMember("args") && next["args"].HasMember("path"));
        if (next.HasMember("args") && next["args"].HasMember("path"))
          CHECK(std::string(next["args"]["path"].GetString()) == errSpill);
      } else {
        CHECK(false && "a stderr overflow must carry the delivery seam");
      }
    }
  }

  {
    // THE PER-CHILD LAUNCH NOTICE (the 2026-11-22 bundle, Task 4): each
    // subagent call owns ITS OWN result body. Two same-round background
    // calls used to share ONE combined body (both rows showed the same
    // launch notice) — each notice carries ITS OWN child's description
    // and session.
    //
    // THE ASSERTIONS ARE ON THE FIELDS, NOT THE PROSE (the operator's
    // rule: no string matching in the tests ✓): the notice is a
    // STRUCTURED value ✓ — its description + its session + its body ✓.
    // The body itself is the model's text ✓ — the tests never match it
    // (a reworded promise must not break the suite ✓).
    const nexus::BackgroundLaunch a = nexus::backgroundLaunch("desc A", "sess-A");
    const nexus::BackgroundLaunch b = nexus::backgroundLaunch("desc B", "sess-B");
    // Each notice names ITS OWN child.
    CHECK(a.description == "desc A");
    CHECK(a.session == "sess-A");
    CHECK(b.description == "desc B");
    CHECK(b.session == "sess-B");
    // The two notices are DIFFERENT bodies (no shared combined notice).
    CHECK(a.body != b.body);
    // Neither body is empty (the model's tool result carries something).
    CHECK(!a.body.empty());
    CHECK(!b.body.empty());
  }

  std::filesystem::remove_all(dir);
  if (failures == 0) std::printf("tools tests PASSED\n");
  return failures == 0 ? 0 : 1;
}

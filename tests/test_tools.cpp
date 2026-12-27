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
    CHECK(r.find("Error:") == 0);
    CHECK(r.find("subagent runtime unavailable") != std::string::npos);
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
  CHECK(tm.executeTool("shell", shellArgs).find("Error:") == 0);

  // --- self_prompt (agentic self-improvement loop) ------------------------
  // Channel wired above: the plugin forwards the prompt to the host
  // handler and returns a queued confirmation.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "prompt", "continue improving the build");
    std::string r = tm.executeTool("self_prompt", a);
    CHECK(r.find("Self-prompt queued") != std::string::npos);
    CHECK(g_selfPromptCaptured == "continue improving the build");
  }
  // Whitespace-only prompt is rejected by the plugin itself.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "prompt", "   ");
    CHECK(tm.executeTool("self_prompt", a).find("Error:") == 0);
  }

  // --- remember (the memory system's OPERATOR channel) ----------------------
  // The tool writes the operator's EXPLICIT fact ✓ — the KV row ✓ (the
  // always-live channel ✓) AND a RECORD ✓ (the store ✓ — so the fact
  // MERGES ✓ instead of accumulating near-duplicates ✓ — the spec §4a ✓).
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "action", "set");
    setStr(a, "key", "deploy.path");
    setStr(a, "value", "scripts/loadtest/deploy.sh");
    setStr(a, "scope", "main");
    const std::string r = tm.executeTool("remember", a);
    CHECK(r.find("remembered deploy.path") != std::string::npos);
    // The KV row ✓ (the explicit channel ✓).
    nexus::ContextManager::MemoryEntry e;
    CHECK(ctx->getMemory("main", "deploy.path", &e));
    CHECK(e.value == "scripts/loadtest/deploy.sh");
    // The RECORD ✓ (the store ✓ — the new memory system ✓).
    const auto recs = ctx->listRecords("main");
    CHECK(recs.size() == 1);
    if (!recs.empty()) {
      CHECK(recs[0].provenance == "operator");
      CHECK(recs[0].fact.find("deploy.path") != std::string::npos);
      CHECK(recs[0].fact.find("scripts/loadtest/deploy.sh") !=
            std::string::npos);
    }
    // `get` still reads the explicit channel ✓ (the tool's contract ✓).
    rapidjson::Document g(rapidjson::kObjectType);
    setStr(g, "action", "get");
    setStr(g, "key", "deploy.path");
    setStr(g, "scope", "main");
    CHECK(tm.executeTool("remember", g) == "scripts/loadtest/deploy.sh");
  }

  // --- clear reconciles the dual-write (G7 — Task 10) -----------------------
  // clear removes BOTH channels ✓: the KV row (the explicit channel ✓) AND
  // the record `set` wrote (the learned channel ✓ — with its bands ✓, the
  // deleteRecord transaction ✓; the band deletion itself is pinned in
  // test_memory_store block 13 ✓). FAIL-OPEN ✓: a missing record never
  // fails the clear ✓ — the KV delete still reports ✓.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "action", "set");
    setStr(a, "key", "clear.reconcile");
    setStr(a, "value", "the clear reconciliation value");
    setStr(a, "scope", "main");
    CHECK(tm.executeTool("remember", a).find("remembered clear.reconcile") !=
          std::string::npos);
    // The record exists ✓ — with the EXACT fact the set computed ✓.
    const auto recs = ctx->listRecords("main");
    std::string rid;
    for (const auto& r : recs)
      if (r.fact == "clear.reconcile: the clear reconciliation value")
        rid = r.id;
    CHECK(!rid.empty());
    // CLEAR ✓ — both channels go ✓.
    rapidjson::Document c(rapidjson::kObjectType);
    setStr(c, "action", "clear");
    setStr(c, "key", "clear.reconcile");
    setStr(c, "scope", "main");
    CHECK(tm.executeTool("remember", c) == "cleared clear.reconcile");
    nexus::ContextManager::MemoryEntry e;
    CHECK(!ctx->getMemory("main", "clear.reconcile", &e));
    bool gone = true;
    for (const auto& r : ctx->listRecords("main"))
      if (r.id == rid) gone = false;
    CHECK(gone);  // the record is gone ✓ — THE G7 RECONCILIATION ✓.
    // FAIL-OPEN ✓ — the record missing, the KV row present: the clear
    // STILL deletes the KV row ✓ (the report is the KV's ✓).
    rapidjson::Document s2(rapidjson::kObjectType);
    setStr(s2, "action", "set");
    setStr(s2, "key", "clear.orphan");
    setStr(s2, "value", "the orphan record case");
    setStr(s2, "scope", "main");
    CHECK(tm.executeTool("remember", s2).find("remembered clear.orphan") !=
          std::string::npos);
    for (const auto& r : ctx->listRecords("main"))
      if (r.fact == "clear.orphan: the orphan record case")
        ctx->deleteRecord(r.id);  // the record goes; the KV row stays ✓.
    rapidjson::Document c2(rapidjson::kObjectType);
    setStr(c2, "action", "clear");
    setStr(c2, "key", "clear.orphan");
    setStr(c2, "scope", "main");
    CHECK(tm.executeTool("remember", c2) == "cleared clear.orphan");
    CHECK(!ctx->getMemory("main", "clear.orphan", &e));
    // And a clear of NOTHING ✓ — the honest report ✓.
    CHECK(tm.executeTool("remember", c2) == "(no memory 'clear.orphan')");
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
    const std::string idA = ctx->rememberRecord(
        "main", "the alpha listing fact names the northern pipeline",
        "operator", "{}", 0.9, "open");
    const std::string idB = ctx->rememberRecord(
        "main", "the beta listing fact names the southern cache",
        "operator", "{}", 0.8, "open");
    CHECK(!idA.empty() && !idB.empty());
    // RECORDS ✓ — both heads are listed ✓ with their fields ✓.
    rapidjson::Document r(rapidjson::kObjectType);
    setStr(r, "action", "records");
    setStr(r, "scope", "main");
    const std::string listing = tm.executeTool("remember", r);
    CHECK(listing.find(idA.substr(0, 12)) != std::string::npos);
    CHECK(listing.find(idB.substr(0, 12)) != std::string::npos);
    CHECK(listing.find("the alpha listing fact names the northern pipeline") !=
          std::string::npos);
    CHECK(listing.find("operator") != std::string::npos);
    CHECK(listing.find("age 0d") != std::string::npos);
    // FORGET ✓ — by prefix ✓, the exact record goes ✓.
    rapidjson::Document f(rapidjson::kObjectType);
    setStr(f, "action", "forget");
    setStr(f, "key", idA.substr(0, 12));
    setStr(f, "scope", "main");
    const std::string fr = tm.executeTool("remember", f);
    CHECK(fr.find("forgot") != std::string::npos);
    bool gone = true;
    for (const auto& rec : ctx->listRecords("main"))
      if (rec.id == idA) gone = false;
    CHECK(gone);
    // ABSENT prefix ✓ — honest ✓.
    rapidjson::Document f2(rapidjson::kObjectType);
    setStr(f2, "action", "forget");
    setStr(f2, "key", "ev_absent");
    setStr(f2, "scope", "main");
    CHECK(tm.executeTool("remember", f2).find("no record") !=
          std::string::npos);
    // AMBIGUOUS prefix ✓ — "ev_" matches the remaining records ✓ honest ✓.
    rapidjson::Document f3(rapidjson::kObjectType);
    setStr(f3, "action", "forget");
    setStr(f3, "key", "ev_");
    setStr(f3, "scope", "main");
    CHECK(tm.executeTool("remember", f3).find("ambiguous") !=
          std::string::npos);
    ctx->deleteRecord(idB);  // clean up ✓
  }

  // shell: bin+args is the single-command shape.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "echo");
    setArray(a, "args", {"hello"});
    std::string r = tm.executeTool("shell", a);
    CHECK(r.find("\"stdout\":\"hello") != std::string::npos);
    CHECK(r.find("\"exit_code\":0") != std::string::npos);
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
    CHECK(r.find("\"exit_code\":0") != std::string::npos);
    CHECK(r.find("\"timed_out\":true") == std::string::npos);
    CHECK(r.find("\"stdout\":\"\"") != std::string::npos);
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
    CHECK(r.find("\"exit_code\":0") != std::string::npos);
    CHECK(r.find("\"timed_out\":true") == std::string::npos);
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
    // Result JSON escapes newlines: bytes "a\na\n" arrive as `a\na\n`.
    CHECK(r.find("a\\na") != std::string::npos);
  }

  // shell: sequence = unix `&&` — runs in order, stops on first failure.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStages(a, "sequence", {{"true"}, {"false"}, {"sh", "-n"}});
    std::string r = tm.executeTool("shell", a);
    // two stages ran, the third never did
    CHECK(r.find("\"stage_exit_codes\":[0,1]") != std::string::npos);
    CHECK(r.find("\"exit_code\":1") != std::string::npos);
  }
  // sequence happy-path: all succeed.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStages(a, "sequence", {{"echo", "x"}, {"echo", "y"}});
    std::string r = tm.executeTool("shell", a);
    CHECK(r.find("\"exit_code\":0") != std::string::npos);
    CHECK(r.find("x") != std::string::npos);
    CHECK(r.find("y") != std::string::npos);
  }

  // shell: mixing shapes (bin + pipeline, or anything+sequence) errors
  // LOUDLY rather than silently picking one.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    setStr(a, "bin", "echo");
    setStages(a, "pipeline", {{"echo"}});
    CHECK(tm.executeTool("shell", a).find("exactly one") != std::string::npos);
  }

  // --- write_file / read_file round-trip ----------------------------------
  rapidjson::Document w(rapidjson::kObjectType);
  setStr(w, "path", dirStr + "sub/dir/file.txt");
  setStr(w, "content", "alpha\nbeta\ngamma\ndelta\n");
  CHECK(tm.executeTool("write_file", w).find("Wrote") == 0);
  rapidjson::Document r(rapidjson::kObjectType);
  setStr(r, "path", dirStr + "sub/dir/file.txt");
  setInt(r, "offset_line", 2);
  setInt(r, "max_lines", 2);
  std::string rd = tm.executeTool("read_file", r);
  CHECK(rd.find("2\tbeta") != std::string::npos);
  CHECK(rd.find("3\tgamma") != std::string::npos);
  CHECK(rd.find("alpha") == std::string::npos);

  // --- edit_file: unique replace / ambiguous reject / not-found reject ----
  rapidjson::Document e1(rapidjson::kObjectType);
  setStr(e1, "path", dirStr + "sub/dir/file.txt");
  setStr(e1, "old_string", "beta");
  setStr(e1, "new_string", "BETA");
  CHECK(tm.executeTool("edit_file", e1).find("Edited") == 0);
  rd = tm.executeTool("read_file", r);  // offset still shows line 2
  CHECK(rd.find("2\tBETA") != std::string::npos);

  // "a" appears twice -> must refuse without replace_all
  rapidjson::Document eDup(rapidjson::kObjectType);
  setStr(eDup, "path", dirStr + "sub/dir/file.txt");
  setStr(eDup, "old_string", "a");
  setStr(eDup, "new_string", "_");
  CHECK(tm.executeTool("edit_file", eDup).find("Error:") == 0);

  rapidjson::Document eAll(rapidjson::kObjectType);
  setStr(eAll, "path", dirStr + "sub/dir/file.txt");
  setStr(eAll, "old_string", "a");
  setStr(eAll, "new_string", "_");
  setBool(eAll, "replace_all", true);
  CHECK(tm.executeTool("edit_file", eAll).find("Edited") == 0);

  rapidjson::Document eMiss(rapidjson::kObjectType);
  setStr(eMiss, "path", dirStr + "sub/dir/file.txt");
  setStr(eMiss, "old_string", "NOT PRESENT ANYWHERE");
  setStr(eMiss, "new_string", "x");
  CHECK(tm.executeTool("edit_file", eMiss).find("Error: old_string not found") == 0);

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
  CHECK(cancelledResult.find("NOT a refusal") != std::string::npos);
  CHECK(cancelledResult.find("may request it again") != std::string::npos);
  std::string afterCancel = tm.executeTool("read_file", r);
  CHECK(afterCancel.find("_") != std::string::npos);  // file untouched
  rapidjson::Document wPerm(rapidjson::kObjectType);
  setStr(wPerm, "path", dirStr + "sub/dir/perm.txt");
  setStr(wPerm, "content", "ok");
  CHECK(tm.executeTool("write_file", wPerm).find("Wrote") == 0);
  CHECK(permissionAsks == 2);  // gated tools each asked exactly once
  permissionAsks = 0;
  tm.setPermissionHandler(
      [](const std::string&, const rapidjson::Value&)
          -> nexus::ToolManager::Permission {
        return nexus::ToolManager::Permission::Denied;
      });
  CHECK(tm.executeTool("edit_file", ePerm).find("permission denied") !=
        std::string::npos);
  permissionAsks = 0;
  tm.setPermissionHandler(nullptr);  // restore: later tests ungated
  (void)permissionAsks;

  // --- glob / grep ---------------------------------------------------------
  rapidjson::Document g(rapidjson::kObjectType);
  setStr(g, "pattern", "**/*.txt");
  setStr(g, "root", dirStr);
  std::string gl = tm.executeTool("glob", g);
  CHECK(gl.find("sub/dir/file.txt") != std::string::npos);

  rapidjson::Document gp(rapidjson::kObjectType);
  setStr(gp, "pattern", "lph_|bet_");
  setStr(gp, "root", dirStr);
  setStr(gp, "glob", "*.txt");
  std::string gr = tm.executeTool("grep", gp);
  CHECK(gr.find("file.txt:") != std::string::npos);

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
  CHECK(doneRes.find("\"text\":\"first task\"") != std::string::npos);
  CHECK(doneRes.find("\"done\":true") != std::string::npos);
  CHECK(doneRes.find("\"done\":false") != std::string::npos);

  rapidjson::Document tc(rapidjson::kObjectType);
  setStr(tc, "action", "clear");
  std::string cleared = tm.executeTool("todo", tc);
  CHECK(cleared.find("\"todos\":[]") != std::string::npos);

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
    CHECK(r.rfind("Error:", 0) != 0);
    CHECK(r.find("you will be notified automatically") != std::string::npos);
    CHECK(r.find("Do NOT poll") != std::string::npos);
    CHECK(r.find("end your turn") != std::string::npos);
    CHECK(r.find("Background job shell-") != std::string::npos);
    // Cleanup: extract the id and kill via the registry directly.
    std::size_t p1 = r.find("shell-");
    std::size_t p2 = r.find_first_not_of("0123456789", p1 + 6);
    if (p1 != std::string::npos && p2 != std::string::npos) {
      std::string kerr;
      reg->killJob("", r.substr(p1, p2 - p1), "test cleanup", kerr);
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
    CHECK(so.find("[output truncated; full output: ") != std::string::npos);
    CHECK(so.find("200000") != std::string::npos && "tail keeps the END");
    CHECK(so.find("\n1\n2\n3") == std::string::npos && "head is dropped");
    std::string spill = nexus::getString(out, "stdout_spill");
    CHECK(!spill.empty());
    std::ifstream sf(spill, std::ios::binary);
    CHECK(sf.good());
    std::string first;
    std::getline(sf, first);
    CHECK(first == "1" && "spill holds the COMPLETE stream from byte 0");
    std::filesystem::remove_all(spill);  // test cleanup of the kept spill
  }
  {
    // Non-zero exit: exit-code marker present (render.ts parity).
    rapidjson::Document out;
    CHECK(shEnvelope("exit 3", out));
    CHECK(nexus::getInt(out, "exit_code") == 3);
    const rapidjson::Value& m = out["markers"];
    CHECK(m.Size() == 1 &&
          std::string(m[0].GetString(), m[0].GetStringLength()) ==
              "[exit code: 3]");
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
    std::string so = nexus::getString(leaked, "stdout");
    CHECK(so.find("leak") == std::string::npos && "NEXUS_* must not leak");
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
    CHECK(nexus::getString(out, "signal") == "TERM");
    const rapidjson::Value& m = out["markers"];
    bool sawTimeoutMarker = false, sawSignalMarker = false;
    for (const auto& mk : m.GetArray()) {
      const std::string text(mk.GetString(), mk.GetStringLength());
      if (text == "[timed out after 1000ms]") sawTimeoutMarker = true;
      if (text == "[killed by signal: TERM]") sawSignalMarker = true;
    }
    CHECK(sawTimeoutMarker && sawSignalMarker);
  }
  {
    // TERM-trapping child: staged kill escalates to KILL after grace —
    // a trapped TERM must NOT hang the tool past timeout+grace.
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "1", 1);
    rapidjson::Document out;
    CHECK(shEnvelope("trap '' TERM; sleep 30", out));
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    CHECK(nexus::getBool(out, "timed_out") == true);
    CHECK(nexus::getString(out, "signal") == "KILL" &&
          "grace expired -> SIGKILL escalation");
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
        CHECK(std::string(next["tool"].GetString()) == "read_file");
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

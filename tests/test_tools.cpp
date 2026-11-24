// Pins the native ToolRegistry contract + builtin tool behaviors that are
// safe to test offline (edit_file, read_file, write_file, todo, glob, grep).
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <json/json.h>

#include "tools/job_registry.h"
#include "tools/tool_manager.h"
#include "tools/subagent.h"
#include "core/context_manager.h"

#include <unistd.h>
#include "tools/tool_manager.h"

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
  CHECK(report.loadedNames.size() >= 18 && "18-tool manifest loaded");

  // --- registry surface ---------------------------------------------------
  auto tools = tm.getToolsJson(/*includeAdmin=*/true);
  CHECK(tools.isArray());
  bool sawShell = false, sawTodo = false;
  for (const auto& t : tools) {
    if (t["function"]["name"].asString() == "shell") sawShell = true;
    if (t["function"]["name"].asString() == "todo") sawTodo = true;
    CHECK(t["function"].isMember("parameters"));
  }
  CHECK(sawShell && sawTodo);
  CHECK(tm.getTool("shell") != nullptr);
  CHECK(tm.getTool("nonexistent") == nullptr);
  CHECK(!tm.executeTool("nonexistent", Json::Value{}).empty());

  // shell rejects free-form `command` — no-shell model is a hard gate.
  Json::Value shellArgs;
  shellArgs["command"] = "echo hi";
  CHECK(tm.executeTool("shell", shellArgs).find("Error:") == 0);

  // --- self_prompt (agentic self-improvement loop) ------------------------
  // Channel wired above: the plugin forwards the prompt to the host
  // handler and returns a queued confirmation.
  {
    Json::Value a;
    a["prompt"] = "continue improving the build";
    std::string r = tm.executeTool("self_prompt", a);
    CHECK(r.find("Self-prompt queued") != std::string::npos);
    CHECK(g_selfPromptCaptured == "continue improving the build");
  }
  // Whitespace-only prompt is rejected by the plugin itself.
  {
    Json::Value a;
    a["prompt"] = "   ";
    CHECK(tm.executeTool("self_prompt", a).find("Error:") == 0);
  }

  // --- remember (the memory system's OPERATOR channel) ----------------------
  // The tool writes the operator's EXPLICIT fact ✓ — the KV row ✓ (the
  // always-live channel ✓) AND a RECORD ✓ (the store ✓ — so the fact
  // MERGES ✓ instead of accumulating near-duplicates ✓ — the spec §4a ✓).
  {
    Json::Value a;
    a["action"] = "set";
    a["key"] = "deploy.path";
    a["value"] = "scripts/loadtest/deploy.sh";
    a["scope"] = "main";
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
    Json::Value g;
    g["action"] = "get";
    g["key"] = "deploy.path";
    g["scope"] = "main";
    CHECK(tm.executeTool("remember", g) == "scripts/loadtest/deploy.sh");
  }

  // shell: bin+args is the single-command shape.
  {
    Json::Value a;
    a["bin"] = "echo";
    a["args"] = Json::Value(Json::arrayValue);
    a["args"].append("hello");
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
    Json::Value a;
    a["bin"] = "cat";
    a["args"] = Json::Value(Json::arrayValue);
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
    Json::Value a;
    a["bin"] = "sh";
    a["args"] = Json::Value(Json::arrayValue);
    a["args"].append("-c");
    a["args"].append("exec 1>&- 2>&-; sleep 0.2; exit 0");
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

  // shell: pipeline = unix `|` — stage output feeds the next stage.
  {
    Json::Value a;
    a["pipeline"] = Json::Value(Json::arrayValue);
    Json::Value s1(Json::arrayValue); s1.append("printf"); s1.append("a\nb\na\n");
    Json::Value s2(Json::arrayValue); s2.append("grep"); s2.append("a");
    a["pipeline"].append(s1);
    a["pipeline"].append(s2);
    std::string r = tm.executeTool("shell", a);
    // Result JSON escapes newlines: bytes "a\na\n" arrive as `a\na\n`.
    CHECK(r.find("a\\na") != std::string::npos);
  }

  // shell: sequence = unix `&&` — runs in order, stops on first failure.
  {
    Json::Value a;
    a["sequence"] = Json::Value(Json::arrayValue);
    Json::Value ok1(Json::arrayValue); ok1.append("true");
    Json::Value bad(Json::arrayValue); bad.append("false");
    Json::Value never(Json::arrayValue); never.append("sh"); never.append("-n");
    a["sequence"].append(ok1); a["sequence"].append(bad); a["sequence"].append(never);
    std::string r = tm.executeTool("shell", a);
    // two stages ran, the third never did
    CHECK(r.find("\"stage_exit_codes\":[0,1]") != std::string::npos);
    CHECK(r.find("\"exit_code\":1") != std::string::npos);
  }
  // sequence happy-path: all succeed.
  {
    Json::Value a;
    a["sequence"] = Json::Value(Json::arrayValue);
    Json::Value s1(Json::arrayValue); s1.append("echo"); s1.append("x");
    Json::Value s2(Json::arrayValue); s2.append("echo"); s2.append("y");
    a["sequence"].append(s1); a["sequence"].append(s2);
    std::string r = tm.executeTool("shell", a);
    CHECK(r.find("\"exit_code\":0") != std::string::npos);
    CHECK(r.find("x") != std::string::npos);
    CHECK(r.find("y") != std::string::npos);
  }

  // shell: mixing shapes (bin + pipeline, or anything+sequence) errors
  // LOUDLY rather than silently picking one.
  {
    Json::Value a;
    a["bin"] = "echo";
    Json::Value pl(Json::arrayValue);
    Json::Value st(Json::arrayValue); st.append("echo");
    pl.append(st);
    a["pipeline"] = pl;
    CHECK(tm.executeTool("shell", a).find("exactly one") != std::string::npos);
  }

  // --- write_file / read_file round-trip ----------------------------------
  Json::Value w;
  w["path"] = dirStr + "sub/dir/file.txt";
  w["content"] = "alpha\nbeta\ngamma\ndelta\n";
  CHECK(tm.executeTool("write_file", w).find("Wrote") == 0);
  Json::Value r;
  r["path"] = dirStr + "sub/dir/file.txt";
  r["offset_line"] = 2;
  r["max_lines"] = 2;
  std::string rd = tm.executeTool("read_file", r);
  CHECK(rd.find("2\tbeta") != std::string::npos);
  CHECK(rd.find("3\tgamma") != std::string::npos);
  CHECK(rd.find("alpha") == std::string::npos);

  // --- edit_file: unique replace / ambiguous reject / not-found reject ----
  Json::Value e1;
  e1["path"] = dirStr + "sub/dir/file.txt";
  e1["old_string"] = "beta";
  e1["new_string"] = "BETA";
  CHECK(tm.executeTool("edit_file", e1).find("Edited") == 0);
  rd = tm.executeTool("read_file", r);  // offset still shows line 2
  CHECK(rd.find("2\tBETA") != std::string::npos);

  Json::Value eDup;  // "a" appears twice -> must refuse without replace_all
  eDup["path"] = dirStr + "sub/dir/file.txt";
  eDup["old_string"] = "a";
  eDup["new_string"] = "_";
  CHECK(tm.executeTool("edit_file", eDup).find("Error:") == 0);

  Json::Value eAll;
  eAll["path"] = dirStr + "sub/dir/file.txt";
  eAll["old_string"] = "a";
  eAll["new_string"] = "_";
  eAll["replace_all"] = true;
  CHECK(tm.executeTool("edit_file", eAll).find("Edited") == 0);

  Json::Value eMiss;
  eMiss["path"] = dirStr + "sub/dir/file.txt";
  eMiss["old_string"] = "NOT PRESENT ANYWHERE";
  eMiss["new_string"] = "x";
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
          const Json::Value& a) -> nexus::ToolManager::Permission {
        ++permissionAsks;
        (void)a;
        // allow writes, cancel edits (the neutral class), deny glob-nevers
        return name == "write_file" ? nexus::ToolManager::Permission::Allowed
                                    : nexus::ToolManager::Permission::Cancelled;
      });
  Json::Value ePerm;
  ePerm["path"] = dirStr + "sub/dir/file.txt";
  ePerm["old_string"] = "_";
  ePerm["new_string"] = "x";
  // CANCELLED (the pass/interrupt class): NOT a refusal — the envelope
  // must say so and invite a re-request.
  std::string cancelledResult = tm.executeTool("edit_file", ePerm);
  CHECK(cancelledResult.find("NOT a refusal") != std::string::npos);
  CHECK(cancelledResult.find("may request it again") != std::string::npos);
  std::string afterCancel = tm.executeTool("read_file", r);
  CHECK(afterCancel.find("_") != std::string::npos);  // file untouched
  Json::Value wPerm;
  wPerm["path"] = dirStr + "sub/dir/perm.txt";
  wPerm["content"] = "ok";
  CHECK(tm.executeTool("write_file", wPerm).find("Wrote") == 0);
  CHECK(permissionAsks == 2);  // gated tools each asked exactly once
  permissionAsks = 0;
  tm.setPermissionHandler(
      [](const std::string&, const Json::Value&) -> nexus::ToolManager::Permission {
        return nexus::ToolManager::Permission::Denied;
      });
  CHECK(tm.executeTool("edit_file", ePerm).find("permission denied") !=
        std::string::npos);
  permissionAsks = 0;
  tm.setPermissionHandler(nullptr);  // restore: later tests ungated
  (void)permissionAsks;

  // --- glob / grep ---------------------------------------------------------
  Json::Value g;
  g["pattern"] = "**/*.txt";
  g["root"] = dirStr;
  std::string gl = tm.executeTool("glob", g);
  CHECK(gl.find("sub/dir/file.txt") != std::string::npos);

  Json::Value gp;
  gp["pattern"] = "lph_|bet_";
  gp["root"] = dirStr;
  gp["glob"] = "*.txt";
  std::string gr = tm.executeTool("grep", gp);
  CHECK(gr.find("file.txt:") != std::string::npos);

  // --- todo -----------------------------------------------------------------
  Json::Value t1;
  t1["action"] = "add";
  t1["item"] = "first task";
  tm.executeTool("todo", t1);
  t1["item"] = "second task";
  tm.executeTool("todo", t1);

  Json::Value td;
  td["action"] = "done";
  td["item"] = "first task";
  std::string doneRes = tm.executeTool("todo", td);
  CHECK(doneRes.find("\"text\":\"first task\"") != std::string::npos);
  CHECK(doneRes.find("\"done\":true") != std::string::npos);
  CHECK(doneRes.find("\"done\":false") != std::string::npos);

  Json::Value tc;
  tc["action"] = "clear";
  std::string cleared = tm.executeTool("todo", tc);
  CHECK(cleared.find("\"todos\":[]") != std::string::npos);

  // --- shell hardening (dsh port): tail-retention/spill, first-cause
  // markers, staged kill, NEXUS_* env scrub ---------------------------------
  // Helper: run `sh -c CMD` through the tool and parse the JSON envelope.
  auto shEnvelope = [&](const std::string& cmd, Json::Value& out) {
    Json::Value a;
    a["bin"] = "sh";
    Json::Value ar(Json::arrayValue);
    ar.append("-c");
    ar.append(cmd);
    a["args"] = ar;
    std::string raw = tm.executeTool("shell", a);
    Json::CharReaderBuilder rb;
    std::istringstream iss(raw);
    std::string errs;
    return Json::parseFromStream(rb, iss, &out, &errs);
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
    Json::Value bg;
    bg["bin"] = "sleep";
    bg["args"].append("30");
    bg["background"] = true;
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
    Json::Value out;
    CHECK(shEnvelope("echo small", out));
    CHECK(out["exit_code"].asInt() == 0);
    CHECK(out["timed_out"].asBool() == false);
    CHECK(out.get("signal", "").asString() == "");
    CHECK(out.get("stdout_spill", "").asString() == "");
    CHECK(out.get("markers", Json::Value(Json::arrayValue)).size() == 0);
  }
  {
    // Over-cap output: tail retained (ends with the LAST bytes), spill
    // file holds the COMPLETE stream, in-band notice + envelope fields.
    Json::Value out;
    CHECK(shEnvelope("seq 1 200000", out));  // ~1.3MB >> 256KiB cap
    CHECK(out["stdout_truncated"].asBool() == true);
    std::string so = out["stdout"].asString();
    CHECK(so.find("[output truncated; full output: ") != std::string::npos);
    CHECK(so.find("200000") != std::string::npos && "tail keeps the END");
    CHECK(so.find("\n1\n2\n3") == std::string::npos && "head is dropped");
    std::string spill = out["stdout_spill"].asString();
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
    Json::Value out;
    CHECK(shEnvelope("exit 3", out));
    CHECK(out["exit_code"].asInt() == 3);
    const Json::Value& m = out["markers"];
    CHECK(m.size() == 1 && m[0].asString() == "[exit code: 3]");
  }
  {
    // NEXUS_* scrub: children never inherit agent-owned env facts.
    Json::Value out;
    CHECK(shEnvelope("env | grep -c '^NEXUS_' || true", out));
    // We set a NEXUS_ var in OUR environment first to prove the scrub.
    Json::Value probe;
    CHECK(shEnvelope("printenv NEXUS_TEST_PROBE", probe) &&
          "baseline: probe var unset");
    setenv("NEXUS_TEST_PROBE", "leak", 1);
    Json::Value leaked;
    CHECK(shEnvelope("printenv NEXUS_TEST_PROBE; true", leaked));
    std::string so = leaked["stdout"].asString();
    CHECK(so.find("leak") == std::string::npos && "NEXUS_* must not leak");
    unsetenv("NEXUS_TEST_PROBE");
  }
  {
    // Timeout + staged kill (test seam: 1s timeout, TERM first; sh traps
    // nothing so TERM wins inside the grace window).
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "1", 1);
    Json::Value out;
    CHECK(shEnvelope("sleep 30", out));
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    CHECK(out["timed_out"].asBool() == true);
    CHECK(out["timed_out_ms"].asInt() == 1000);
    CHECK(out["signal"].asString() == "TERM");
    const Json::Value& m = out["markers"];
    bool sawTimeoutMarker = false, sawSignalMarker = false;
    for (const auto& mk : m) {
      if (mk.asString() == "[timed out after 1000ms]") sawTimeoutMarker = true;
      if (mk.asString() == "[killed by signal: TERM]") sawSignalMarker = true;
    }
    CHECK(sawTimeoutMarker && sawSignalMarker);
  }
  {
    // TERM-trapping child: staged kill escalates to KILL after grace —
    // a trapped TERM must NOT hang the tool past timeout+grace.
    setenv("NEXUS_TEST_SHELL_TIMEOUT_S", "1", 1);
    Json::Value out;
    CHECK(shEnvelope("trap '' TERM; sleep 30", out));
    unsetenv("NEXUS_TEST_SHELL_TIMEOUT_S");
    CHECK(out["timed_out"].asBool() == true);
    CHECK(out["signal"].asString() == "KILL" &&
          "grace expired -> SIGKILL escalation");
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

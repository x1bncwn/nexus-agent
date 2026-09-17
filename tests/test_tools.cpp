// Pins the native ToolRegistry contract + builtin tool behaviors that are
// safe to test offline (edit_file, read_file, write_file, todo, glob, grep).
#include <filesystem>
#include <fstream>

#include "core/tool_manager.h"
#include "../src/tools/native_tool.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace nexus {
void registerBuiltinTools(ToolManager& tm);  // under test
}

int main() {
  std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "nexus_agent_tools_test";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string dirStr = dir.string() + "/";

  nexus::ToolManager tm;
  nexus::registerBuiltinTools(tm);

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

  std::filesystem::remove_all(dir);
  if (failures == 0) std::printf("tools tests PASSED\n");
  return failures == 0 ? 0 : 1;
}

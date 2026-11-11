// Pins the Stage-1 outbound MCP server protocol core: ndjson JSON-RPC
// framing, initialize version negotiation, notification silence, and
// tools/list surface filtering. Spec:
// plans/2026-09-30-mcp-bridge-stage1-design.md. Pure logic — no pipes,
// no network; handleLine is fed strings directly.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include <json/json.h>

#include "config.h"
#include "mcp/mcp_server.h"
#include "tools/tool_manager.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

// A ToolManager loaded exactly the way the serve-mode entry will load it
// (manifest + lib dir from the source tree; no ContextManager, no ask
// handler, no self-prompt — the actor-coupled setters stay unset).
static std::shared_ptr<nexus::ToolManager> loadedToolManager() {
  auto tm = std::make_shared<nexus::ToolManager>();
  tm->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
  auto report = tm->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json",
                                 /*force=*/true);
  CHECK(report.ok);
  return tm;
}

// Feed one ndjson line through the server and parse the response. Fails
// the test (via CHECK) when handleLine returns nullopt or unparseable
// output — every request-type line here MUST produce a response object.
static Json::Value call(mcp::McpServer& s, const std::string& line) {
  auto resp = s.handleLine(line);
  CHECK(resp.has_value());
  if (!resp.has_value()) return Json::Value();
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> r(b.newCharReader());
  Json::Value out;
  std::string errs;
  CHECK(r->parse(resp->data(), resp->data() + resp->size(), &out, &errs));
  return out;
}

static std::string jstr(const Json::Value& v) { return v.asString(); }

int main() {
  auto tm = loadedToolManager();
  mcp::McpServer server(tm, {} /* empty expose list = curated default */);

  // --- 1/2. initialize: version negotiation -------------------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":)"
        R"({"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":)"
        R"({"name":"test","version":"0"}}})");
    CHECK(jstr(r["result"]["protocolVersion"]) == "2025-03-26");
    CHECK(jstr(r["result"]["capabilities"]["tools"].toStyledString()) != "");
    CHECK(jstr(r["result"]["serverInfo"]["name"]) == "nexus-agent");
    CHECK(r["result"]["serverInfo"].isMember("version"));
  }
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":)"
        R"({"protocolVersion":"1999-01-01","capabilities":{},"clientInfo":)"
        R"({"name":"test","version":"0"}}})");
    CHECK(jstr(r["result"]["protocolVersion"]) == "2025-06-18");
  }

  // --- 3. initialized() flips after initialize -----------------------------
  CHECK(server.initialized());

  // --- 4. notifications/initialized: no response, no throw ----------------
  {
    auto resp = server.handleLine(
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    CHECK(!resp.has_value());
  }

  // --- 5. tools/list: curated 15, sorted, schemas present ------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
    const Json::Value& tools = r["result"]["tools"];
    CHECK(tools.isArray());
    CHECK(tools.size() == 15);
    static const std::vector<std::string> kExpected = {
        "edit_file", "glob", "grep", "history", "job_kill", "job_list",
        "job_output", "read_file", "remember", "shell", "think", "todo",
        "web_fetch", "web_search", "write_file"};
    bool sawShell = false, sawAskUser = false, sawSubagent = false;
    std::string prev;
    for (const auto& t : tools) {
      CHECK(t["inputSchema"].isObject());
      CHECK(t["inputSchema"].isMember("properties"));
      const std::string name = jstr(t["name"]);
      if (name == "shell") sawShell = true;
      if (name == "ask_user") sawAskUser = true;
      if (name == "subagent") sawSubagent = true;
      if (!prev.empty()) CHECK(prev < name);  // sorted
      prev = name;
    }
    CHECK(sawShell && !sawAskUser && !sawSubagent);
  }

  // --- 6. string id echoed verbatim (type preserved) ----------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":"abc","method":"tools/list"})");
    CHECK(r["id"].isString());
    CHECK(jstr(r["id"]) == "abc");
  }

  // --- 7. ping -> empty result ---------------------------------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":4,"method":"ping"})");
    CHECK(r["result"] == Json::Value(Json::objectValue));
  }

  // --- 8. tools/call happy path: read_file on a temp file --------------
  {
    const std::string tmpPath =
        (std::filesystem::temp_directory_path() /
         ("mcp_server_test_" + std::to_string(::getpid()) + ".txt"))
            .string();
    { std::ofstream out(tmpPath); out << "mcp stage1 hello\n"; }
    std::ostringstream req;
    req << R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"read_file","arguments":{"path":")"
        << tmpPath << R"("}}})";
    Json::Value r = call(server, req.str());
    CHECK(!r["result"]["isError"].asBool());
    const Json::Value& content = r["result"]["content"];
    CHECK(content.isArray() && content.size() > 0);
    CHECK(jstr(content[0]["type"]) == "text");
    CHECK(jstr(content[0]["text"]).find("mcp stage1 hello") !=
          std::string::npos);
  }

  // --- 9. tools/call on a missing path -> isError ------------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"read_file","arguments":{"path":"/nonexistent-file-xyz"}}})");
    CHECK(r["result"]["isError"].asBool());
    CHECK(jstr(r["result"]["content"][0]["text"]).rfind("Error:", 0) == 0);
  }

  // --- 10. tools/call failing schema validation -> isError ---------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"read_file","arguments":{"bogus_key":1}}})");
    CHECK(r["result"]["isError"].asBool());
    CHECK(jstr(r["result"]["content"][0]["text"]).rfind("Error:", 0) == 0);
  }

  // --- 11. tools/call with unknown tool name -> isError ------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"not_a_tool","arguments":{}}})");
    CHECK(r["result"]["isError"].asBool());
    CHECK(jstr(r["result"]["content"][0]["text"]).find("tool not loaded") !=
          std::string::npos);
  }

  // --- 12. request before initialize -> -32002, state intact -------------
  {
    mcp::McpServer fresh(tm, {});
    Json::Value r = call(fresh,
        R"({"jsonrpc":"2.0","id":20,"method":"tools/call","params":{"name":"read_file","arguments":{"path":"/etc/hostname"}}})");
    CHECK(r["error"]["code"].asInt() == -32002);
    Json::Value ok = call(fresh,
        R"({"jsonrpc":"2.0","id":21,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    CHECK(ok["result"].isMember("serverInfo"));
  }

  // --- 13. unknown method (with id) -> -32601 -----------------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":22,"method":"resources/list","params":{}})");
    CHECK(r["error"]["code"].asInt() == -32601);
  }

  // --- 14. malformed line -> -32600 with id null, loop survives -----------
  {
    Json::Value r = call(server, "{not json");
    CHECK(r["error"]["code"].asInt() == -32600);
    CHECK(r["id"].isNull());
    Json::Value ok = call(server,
        R"({"jsonrpc":"2.0","id":23,"method":"ping"})");
    CHECK(ok["result"].isObject());
  }

  // --- 15. unknown notification (no id) -> silence ------------------------
  {
    auto resp = server.handleLine(
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":99}})");
    CHECK(!resp.has_value());
  }

  // --- 16. tools/call with NO arguments member -> validation isError ------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":24,"method":"tools/call","params":{"name":"read_file"}})");
    CHECK(r["result"]["isError"].asBool());
    CHECK(jstr(r["result"]["content"][0]["text"]).rfind("Error:", 0) == 0);
  }

  // --- 17. tools/call with STRING arguments -> same coercion path ---------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":25,"method":"tools/call","params":{"name":"read_file","arguments":"foo"}})");
    CHECK(r["result"]["isError"].asBool());
  }

  // --- 18/19/20/21. run() loop: EOF, jobs, lifecycle, oversized lines ----
  {
    // 18. empty stdin -> exit 0, nothing written
    mcp::McpServer emptyRun(tm, {});
    std::istringstream in;
    std::ostringstream out;
    CHECK(emptyRun.run(in, out) == 0);
    CHECK(out.str().empty());

    // 19. background shell + job_output (ids are <kind>-N: first is shell-1)
    {
      mcp::McpServer jobsServer(tm, {});
      std::istringstream jin(
          R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})"
          "\n"
          R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
          "\n"
          R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"shell","arguments":{"bin":"echo","args":["hello-from-job"],"background":true}}})"
          "\n"
          R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"job_output","arguments":{"job_id":"shell-1","wait":true,"timeout_ms":4000}}})"
          "\n");
      std::ostringstream jout;
      CHECK(jobsServer.run(jin, jout) == 0);
      std::istringstream lines(jout.str());
      std::string l;
      std::vector<Json::Value> rs;
      while (std::getline(lines, l)) {
        Json::CharReaderBuilder b;
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        Json::Value v;
        CHECK(r->parse(l.data(), l.data() + l.size(), &v, nullptr));
        rs.push_back(v);
      }
      CHECK(rs.size() == 3);  // notification produced no line
      CHECK(rs[0]["id"].asInt() == 1);
      CHECK(rs[1]["id"].asInt() == 2);
      CHECK(jstr(rs[1]["result"]["content"][0]["text"]).find(
                "Background job shell-1 started") != std::string::npos);
      CHECK(rs[2]["id"].asInt() == 3);
      CHECK(!rs[2]["result"]["isError"].asBool());
      CHECK(jstr(rs[2]["result"]["content"][0]["text"]).find(
                "hello-from-job") != std::string::npos);
    }

    // 20. EOF kills live jobs: spawn sleep 30, close stdin, assert reaped
    {
      mcp::McpServer killServer(tm, {});
      std::istringstream kin(
          R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})"
          "\n"
          R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"shell","arguments":{"bin":"sleep","args":["30"],"background":true}}})"
          "\n");
      std::ostringstream kout;
      CHECK(killServer.run(kin, kout) == 0);
      // killAll (blocking reap) ran at EOF: no unreaped child remains. A
      // still-running orphan would show up as waitpid > 0 here.
      int st = 0;
      CHECK(waitpid(-1, &st, WNOHANG) == -1);
    }

    // 21. oversized line (>1MiB) -> -32600, loop survives
    {
      mcp::McpServer bigServer(tm, {});
      const std::string filler(1 << 20, 'x');
      std::istringstream bin(
          "{" + filler + "\n" +
          R"({"jsonrpc":"2.0","id":1,"method":"ping"})" + "\n");
      std::ostringstream bout;
      CHECK(bigServer.run(bin, bout) == 0);
      std::istringstream lines(bout.str());
      std::string l;
      int n = 0;
      while (std::getline(lines, l)) {
        Json::CharReaderBuilder b;
        std::unique_ptr<Json::CharReader> r(b.newCharReader());
        Json::Value v;
        CHECK(r->parse(l.data(), l.data() + l.size(), &v, nullptr));
        if (n == 0) {
          CHECK(v["error"]["code"].asInt() == -32600);
          CHECK(v["id"].isNull());
        } else {
          CHECK(v["id"].asInt() == 1);
          CHECK(v["result"].isObject());
        }
        ++n;
      }
      CHECK(n == 2);
    }
  }

  // --- 25-27. config: mcp.expose parsing (schema-validated) --------------
  {
    // chdir to the source root so the loader's schema check is ACTIVE
    // (schemas/ is CWD-relative; root schema is additionalProperties:false,
    // so these tests also pin the schema's mcp entry).
    const auto oldCwd = std::filesystem::current_path();
    std::filesystem::current_path(NEXUS_SOURCE_DIR);
    const std::string cfgPath =
        (std::filesystem::temp_directory_path() /
         ("mcp_cfg_" + std::to_string(::getpid()) + ".json"))
            .string();
    {
      std::ofstream o(cfgPath);
      o << R"({"mcp":{"expose":["read_file","glob"]}})";
    }
    agent::Config cfg;
    CHECK(agent::loadConfig(cfgPath, "", cfg));
    CHECK(cfg.mcpExpose.size() == 2);
    CHECK(cfg.mcpExpose[0] == "read_file");
    CHECK(cfg.mcpExpose[1] == "glob");

    {  // 26. absent mcp key -> curated defaults (empty vector)
      { std::ofstream o(cfgPath); o << R"({})"; }  // flush on scope exit
      agent::Config cfg2;
      CHECK(agent::loadConfig(cfgPath, "", cfg2));
      CHECK(cfg2.mcpExpose.empty());
    }
    {  // 27. non-array expose -> schema rejects, loadConfig false
      { std::ofstream o(cfgPath); o << R"({"mcp":{"expose":"x"}})"; }
      agent::Config cfg3;
      CHECK(!agent::loadConfig(cfgPath, "", cfg3));
    }
    std::filesystem::remove(cfgPath);
    std::filesystem::current_path(oldCwd);
  }

  // --- 28. exposeList replaces the default surface ------------------------
  {
    mcp::McpServer one(tm, {"read_file"});
    Json::Value r = call(one,
        R"({"jsonrpc":"2.0","id":30,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    (void)r;
    Json::Value list = call(one,
        R"({"jsonrpc":"2.0","id":31,"method":"tools/list"})");
    const Json::Value& tools = list["result"]["tools"];
    CHECK(tools.size() == 1);
    CHECK(jstr(tools[0]["name"]) == "read_file");
  }

  // --- 29-32. malformed params/method shapes must not kill the server ----
  // (review C1: non-object params / non-string method previously threw
  // Json::LogicError -> std::terminate -> SIGABRT on the real binary)
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":40,"method":"tools/call","params":5})");
    CHECK(r["error"]["code"].asInt() == -32602);  // coerced {}: name missing
    Json::Value ok = call(server,
        R"({"jsonrpc":"2.0","id":41,"method":"ping"})");
    CHECK(ok["result"].isObject());  // loop survived
  }
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":42,"method":"initialize","params":5})");
    CHECK(r["result"]["protocolVersion"].asString() == "2025-06-18");
  }
  {
    auto resp = server.handleLine(
        R"({"jsonrpc":"2.0","method":{"x":1}})");
    CHECK(!resp.has_value());  // malformed notification: silence, no death
  }
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":43,"method":["x"]})");
    CHECK(r["error"]["code"].asInt() == -32601);
  }

  // --- 33. exposed ask_user must answer isError (review I1) ---------------
  {
    mcp::McpServer askServer(tm, {"ask_user"});
    (void)call(askServer,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    Json::Value r = call(askServer,
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ask_user","arguments":{"question":"hi"}}})");
    CHECK(r["result"]["isError"].asBool());
    CHECK(jstr(r["result"]["content"][0]["text"]).rfind("Error:", 0) == 0);
  }

  // --- 34. surface filters on LOADED plugins, not the manifest (I2) -------
  {
    // findLibraryPath falls back to CWD-relative tools/lib — park in an
    // empty dir so every resolution path misses and dlopens genuinely fail.
    const auto preCwd = std::filesystem::current_path();
    const auto emptyDir =
        std::filesystem::temp_directory_path() /
        ("mcp_empty_cwd_" + std::to_string(::getpid()));
    std::filesystem::create_directories(emptyDir);
    std::filesystem::current_path(emptyDir);
    auto tmBroken = std::make_shared<nexus::ToolManager>();
    tmBroken->setPluginLibDir("/nonexistent-lib-dir");
    (void)tmBroken->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json",
                                 /*force=*/true);
    mcp::McpServer deadSurface(tmBroken, {});
    (void)call(deadSurface,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    Json::Value list = call(deadSurface,
        R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    CHECK(list["result"]["tools"].size() == 0);  // dead .so must not be advertised
    std::filesystem::current_path(preCwd);
    std::filesystem::remove_all(emptyDir);
  }

  if (failures > 0) {
    std::printf("mcp_server core: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("mcp_server core: all tests passed\n");
  return 0;
}

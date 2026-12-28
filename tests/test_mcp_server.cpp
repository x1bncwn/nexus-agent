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

#include "core/json_util.h"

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

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  for (const auto& l : splitLines(text))
    if (l == line) return true;
  return false;
}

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
static rapidjson::Document call(mcp::McpServer& s, const std::string& line) {
  auto resp = s.handleLine(line);
  CHECK(resp.has_value());
  if (!resp.has_value()) return rapidjson::Document();
  rapidjson::Document out;
  CHECK(nexus::parseJson(*resp, out));
  return out;
}

static std::string jstr(const rapidjson::Value& v) {
  if (!v.IsString()) return std::string();
  return std::string(v.GetString(), v.GetStringLength());
}

int main() {
  auto tm = loadedToolManager();
  mcp::McpServer server(tm, {} /* empty expose list = curated default */);

  // --- 1/2. initialize: version negotiation -------------------------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":)"
        R"({"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":)"
        R"({"name":"test","version":"0"}}})");
    CHECK(jstr(r["result"]["protocolVersion"]) == "2025-03-26");
    CHECK(r["result"]["capabilities"]["tools"].IsObject());
    CHECK(jstr(r["result"]["serverInfo"]["name"]) == "nexus-agent");
    CHECK(r["result"]["serverInfo"].HasMember("version"));
  }
  {
    rapidjson::Document r = call(server,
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

  // --- 5. tools/list: curated 14, sorted, schemas present ------------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
    const rapidjson::Value& tools = r["result"]["tools"];
    CHECK(tools.IsArray());
    CHECK(tools.Size() == 14);
    static const std::vector<std::string> kExpected = {
        "edit_file", "glob", "grep", "job_kill", "job_list",
        "job_output", "read_file", "remember", "shell", "think",
        "todo", "web_fetch", "web_search", "write_file"};
    bool sawShell = false, sawAskUser = false, sawSubagent = false;
    std::string prev;
    for (const auto& t : tools.GetArray()) {
      CHECK(t["inputSchema"].IsObject());
      CHECK(t["inputSchema"].HasMember("properties"));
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
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":"abc","method":"tools/list"})");
    CHECK(r["id"].IsString());
    CHECK(jstr(r["id"]) == "abc");
  }

  // --- 7. ping -> empty result ---------------------------------------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":4,"method":"ping"})");
    CHECK(r["result"].IsObject() && r["result"].ObjectEmpty());
  }

  // --- 8. tools/call happy path: read_file on a temp file --------------
  {
    const std::string tmpPath =
        (std::filesystem::temp_directory_path() /
         ("mcp_server_test_" + std::to_string(::getpid()) + ".txt"))
            .string();
    // The fixture's OWN content ✓ — hoisted so the expected line can be
    // COMPUTED from it ✓ (fixture-input fidelity ✓).
    const std::string fixtureText = "mcp stage1 hello";
    { std::ofstream out(tmpPath); out << fixtureText << "\n"; }
    std::ostringstream req;
    req << R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"read_file","arguments":{"path":")"
        << tmpPath << R"("}}})";
    rapidjson::Document r = call(server, req.str());
    CHECK(!r["result"]["isError"].GetBool());
    const rapidjson::Value& content = r["result"]["content"];
    CHECK(content.IsArray() && content.Size() > 0);
    CHECK(jstr(content[0]["type"]) == "text");
    // Typed ✓ — the result carries the fixture's OWN line as an EXACT
    // line ✓ (the numbering framing "1\t" is computed from the fixture —
    // the first line ✓ — the echo-class framing ✓).
    CHECK(hasExactLine(jstr(content[0]["text"]), "1\t" + fixtureText));
  }

  // --- 9. tools/call on a missing path -> isError ------------------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"read_file","arguments":{"path":"/nonexistent-file-xyz"}}})");
    CHECK(r["result"]["isError"].GetBool());
    // Typed ✓ — the isError BOOL above is the carrier ✓ (a typed member
    // ✓); the content text's "Error:" discriminator is the product's ✓
    // never pinned ✓ (degraded per the categorical rule ✓).
  }

  // --- 10. tools/call failing schema validation -> isError ---------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"read_file","arguments":{"bogus_key":1}}})");
    CHECK(r["result"]["isError"].GetBool());
    // Typed ✓ — the isError BOOL above is the carrier ✓ (a typed member
    // ✓); the content text's "Error:" discriminator is the product's ✓
    // never pinned ✓ (degraded per the categorical rule ✓).
  }

  // --- 11. tools/call with unknown tool name -> isError ------------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"not_a_tool","arguments":{}}})");
    CHECK(r["result"]["isError"].GetBool());
    // Typed ✓ — the isError BOOL above is the carrier ✓; the "tool not
    // loaded" detail wording is the product's ✓ never pinned ✓
    // (degraded ✓ — a typed error channel would restore per-field
    // coverage, flagged in the audit plan ✓).
  }

  // --- 12. request before initialize -> -32002, state intact -------------
  {
    mcp::McpServer fresh(tm, {});
    rapidjson::Document r = call(fresh,
        R"({"jsonrpc":"2.0","id":20,"method":"tools/call","params":{"name":"read_file","arguments":{"path":"/etc/hostname"}}})");
    CHECK(r["error"]["code"].GetInt() == -32002);
    rapidjson::Document ok = call(fresh,
        R"({"jsonrpc":"2.0","id":21,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    CHECK(ok["result"].HasMember("serverInfo"));
  }

  // --- 13. unknown method (with id) -> -32601 -----------------------------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":22,"method":"resources/list","params":{}})");
    CHECK(r["error"]["code"].GetInt() == -32601);
  }

  // --- 14. malformed line -> -32600 with id null, loop survives -----------
  {
    rapidjson::Document r = call(server, "{not json");
    CHECK(r["error"]["code"].GetInt() == -32600);
    CHECK(r["id"].IsNull());
    rapidjson::Document ok = call(server,
        R"({"jsonrpc":"2.0","id":23,"method":"ping"})");
    CHECK(ok["result"].IsObject());
  }

  // --- 15. unknown notification (no id) -> silence ------------------------
  {
    auto resp = server.handleLine(
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":99}})");
    CHECK(!resp.has_value());
  }

  // --- 16. tools/call with NO arguments member -> validation isError ------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":24,"method":"tools/call","params":{"name":"read_file"}})");
    CHECK(r["result"]["isError"].GetBool());
    // Typed ✓ — the isError BOOL above is the carrier ✓ (a typed member
    // ✓); the content text's "Error:" discriminator is the product's ✓
    // never pinned ✓ (degraded per the categorical rule ✓).
  }

  // --- 17. tools/call with STRING arguments -> same coercion path ---------
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":25,"method":"tools/call","params":{"name":"read_file","arguments":"foo"}})");
    CHECK(r["result"]["isError"].GetBool());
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
      std::vector<rapidjson::Document> rs;
      while (std::getline(lines, l)) {
        rapidjson::Document v;
        CHECK(nexus::parseJson(l, v));
        rs.push_back(std::move(v));
      }
      CHECK(rs.size() == 3);  // notification produced no line
      CHECK(rs[0]["id"].GetInt() == 1);
      CHECK(rs[1]["id"].GetInt() == 2);
      // The launch notice's WORDING is the product's ✓ never pinned ✓
      // (degraded ✓ — the response identity is carried by the id check
      // above ✓; the <kind>-N id predictability is pinned by the
      // job_registry suite ✓).
      CHECK(rs[2]["id"].GetInt() == 3);
      CHECK(!rs[2]["result"]["isError"].GetBool());
      // Typed ✓ — the job's output carries the fixture's OWN echo text
      // ✓ (the fixture feeds "hello-from-job" to the shell ✓ — EXACT
      // line of the result text ✓ — fixture-input fidelity ✓).
      CHECK(hasExactLine(jstr(rs[2]["result"]["content"][0]["text"]),
                         "hello-from-job"));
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
        rapidjson::Document v;
        CHECK(nexus::parseJson(l, v));
        if (n == 0) {
          CHECK(v["error"]["code"].GetInt() == -32600);
          CHECK(v["id"].IsNull());
        } else {
          CHECK(v["id"].GetInt() == 1);
          CHECK(v["result"].IsObject());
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
    rapidjson::Document r = call(one,
        R"({"jsonrpc":"2.0","id":30,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    (void)r;
    rapidjson::Document list = call(one,
        R"({"jsonrpc":"2.0","id":31,"method":"tools/list"})");
    const rapidjson::Value& tools = list["result"]["tools"];
    CHECK(tools.Size() == 1);
    CHECK(jstr(tools[0]["name"]) == "read_file");
  }

  // --- 29-32. malformed params/method shapes must not kill the server ----
  // (review C1: non-object params / non-string method previously threw
  // through the untyped accessor -> std::terminate -> SIGABRT)
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":40,"method":"tools/call","params":5})");
    CHECK(r["error"]["code"].GetInt() == -32602);  // coerced {}: name missing
    rapidjson::Document ok = call(server,
        R"({"jsonrpc":"2.0","id":41,"method":"ping"})");
    CHECK(ok["result"].IsObject());  // loop survived
  }
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":42,"method":"initialize","params":5})");
    CHECK(jstr(r["result"]["protocolVersion"]) == "2025-06-18");
  }
  {
    auto resp = server.handleLine(
        R"({"jsonrpc":"2.0","method":{"x":1}})");
    CHECK(!resp.has_value());  // malformed notification: silence, no death
  }
  {
    rapidjson::Document r = call(server,
        R"({"jsonrpc":"2.0","id":43,"method":["x"]})");
    CHECK(r["error"]["code"].GetInt() == -32601);
  }

  // --- 33. exposed ask_user must answer isError (review I1) ---------------
  {
    mcp::McpServer askServer(tm, {"ask_user"});
    (void)call(askServer,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}}})");
    rapidjson::Document r = call(askServer,
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ask_user","arguments":{"question":"hi"}}})");
    CHECK(r["result"]["isError"].GetBool());
    // Typed ✓ — the isError BOOL above is the carrier ✓ (a typed member
    // ✓); the content text's "Error:" discriminator is the product's ✓
    // never pinned ✓ (degraded per the categorical rule ✓).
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
    rapidjson::Document list = call(deadSurface,
        R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    CHECK(list["result"]["tools"].Size() == 0);  // dead .so must not be advertised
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

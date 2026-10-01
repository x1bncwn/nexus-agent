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

#include <unistd.h>

#include <json/json.h>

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

  // --- 5. tools/list: curated 13, sorted, schemas present ------------------
  {
    Json::Value r = call(server,
        R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
    const Json::Value& tools = r["result"]["tools"];
    CHECK(tools.isArray());
    CHECK(tools.size() == 13);
    static const std::vector<std::string> kExpected = {
        "edit_file", "glob", "grep", "job_kill", "job_list",
        "job_output", "read_file", "shell", "think", "todo",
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

  if (failures > 0) {
    std::printf("mcp_server core: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("mcp_server core: all tests passed\n");
  return 0;
}

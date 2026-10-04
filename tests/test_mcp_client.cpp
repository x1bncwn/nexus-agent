// Pins the Stage-2 inbound MCP bridge: ToolManager virtual tools (host-side
// dispatch — the registerVirtualTool path), the stdio McpClient against the
// repo's own Stage-1 serve binary as fixture, the mcp_servers config, and
// the manager that ties them together. Spec:
// plans/2026-10-01-mcp-bridge-stage2-design.md. Pure logic + subprocess
// fixtures; no network.
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <json/json.h>

#include "config.h"
#include "mcp/mcp_client.h"
#include "tools/tool_manager.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

// ---------------------------------------------------------------------------
// Part A: ToolManager virtual tools (Task 1)
// ---------------------------------------------------------------------------

static std::shared_ptr<nexus::ToolManager> loadedToolManager() {
  auto tm = std::make_shared<nexus::ToolManager>();
  tm->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
  auto report = tm->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json",
                                 /*force=*/true);
  CHECK(report.ok);
  return tm;
}

static Json::Value objectSchema() {
  Json::Value schema(Json::objectValue);
  schema["type"] = "object";
  schema["additionalProperties"] = false;
  Json::Value props(Json::objectValue);
  Json::Value path;
  path["type"] = "string";
  path["description"] = "a path";
  props["path"] = path;
  schema["properties"] = props;
  Json::Value req(Json::arrayValue);
  req.append("path");
  schema["required"] = req;
  return schema;
}

static void testVirtualTools() {
  auto tm = loadedToolManager();
  int dispatchRuns = 0;

  // 1. registration + catalog + dispatch
  CHECK(tm->registerVirtualTool(
      "virt_echo", "test echo", objectSchema(),
      [&](const Json::Value& args) -> std::string {
        ++dispatchRuns;
        return "echo:" + args.get("path", "").asString();
      }));
  {
    Json::Value cat = tm->getToolsJson(false);
    const Json::Value* entry = nullptr;
    for (const auto& t : cat)
      if (t["function"]["name"].asString() == "virt_echo") entry = &t;
    CHECK(entry != nullptr);
    if (entry) {
      CHECK((*entry)["function"]["description"].asString() == "test echo");
      CHECK((*entry)["function"]["parameters"].isObject());
    }
    Json::Value args(Json::objectValue);
    args["path"] = "x";
    CHECK(tm->executeTool("virt_echo", args) == "echo:x");
    CHECK(dispatchRuns == 1);
  }

  // 2. duplicate name rejected, first stays
  CHECK(!tm->registerVirtualTool(
      "virt_echo", "imposter", objectSchema(),
      [](const Json::Value&) -> std::string { return "imposter"; }));
  Json::Value args2(Json::objectValue);
  args2["path"] = "y";
  CHECK(tm->executeTool("virt_echo", args2) == "echo:y");

  // 3. shadowing a manifest plugin rejected
  CHECK(!tm->registerVirtualTool(
      "read_file", "imposter", objectSchema(),
      [](const Json::Value&) -> std::string { return "imposter"; }));

  // 4. validation BEFORE dispatch: wrong args never reach the dispatcher
  {
    const int runsBefore = dispatchRuns;
    Json::Value bad(Json::objectValue);
    bad["wrong"] = 1;
    const std::string r = tm->executeTool("virt_echo", bad);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(dispatchRuns == runsBefore);
  }

  // 5. dispatcher throws -> "Error: ..." (process survives: we are here)
  CHECK(tm->registerVirtualTool(
      "virt_throw", "throws", objectSchema(),
      [](const Json::Value&) -> std::string {
        throw std::runtime_error("kaboom");
      }));
  {
    const std::string r = tm->executeTool("virt_throw", args2);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("kaboom") != std::string::npos);
  }

  // 6. isToolLoaded sees virtuals
  CHECK(tm->isToolLoaded("virt_echo"));
  CHECK(!tm->isToolLoaded("virt_not_registered"));

  // 7. review M11: virtual (external/untrusted) schemas do NOT get
  // regex-pattern enforcement — std::regex on hostile patterns is a
  // worker-stall surface. Type/required/properties checks still apply.
  {
    Json::Value hostile = objectSchema();
    Json::Value& props = hostile["properties"];
    props["path"]["pattern"] = "^(a+)+$";  // classic ReDoS bomb
    CHECK(tm->registerVirtualTool(
        "virt_patterned", "untrusted", hostile,
        [](const Json::Value& args) -> std::string {
          return "ok:" + args.get("path", "").asString();
        }));
    Json::Value args(Json::objectValue);
    args["path"] =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!";
    const std::string r = tm->executeTool("virt_patterned", args);
    CHECK(r.rfind("Error:", 0) != 0);  // pattern NOT enforced for virtuals
    CHECK(r == "ok:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
               "aaaaaa!");
  }
}

// ---------------------------------------------------------------------------
// Part B: McpClient protocol against the Stage-1 serve binary + scripted
// python one-liner servers (Task 2)
// ---------------------------------------------------------------------------

#include <cstdlib>  // setenv

// The repo's own Stage-1 server as the fixture: CWD-independent via
// absolute tools paths in a temp config (serve mode takes --config).
static std::string fixtureConfigPath() {
  const std::string p =
      (std::filesystem::temp_directory_path() /
       ("mcp_fixture_cfg_" + std::to_string(::getpid()) + ".json"))
          .string();
  { std::ofstream o(p); o << "{\"tools_config_path\":\""
      << NEXUS_SOURCE_DIR "/tools/tools.json\",\"tools_lib_dir\":\""
      << NEXUS_SOURCE_DIR "/tools/lib\",\"mcp\":{\"expose\":[\"read_file\"]}}"; }
  return p;
}

static std::vector<std::string> fixtureArgv() {
  return {std::string(NEXUS_SOURCE_DIR "/build/nexus-agent"), "--mcp-serve",
          "--config", fixtureConfigPath()};
}

static std::vector<std::string> pyArgv(const std::string& script) {
  return {std::string("/usr/bin/python3"), "-c", script};
}

static void testMcpClientProtocol() {
  const std::string tmpFile =
      (std::filesystem::temp_directory_path() /
       ("mcp_client_body_" + std::to_string(::getpid()) + ".txt"))
          .string();
  { std::ofstream o(tmpFile); o << "stage2 fixture body\n"; }

  // 7/8. real fixture: connect, list, call
  {
    mcp::McpClient c("fixture", fixtureArgv(), {}, NEXUS_SOURCE_DIR);
    CHECK(c.connect(10000));
    CHECK(c.alive());
    auto tools = c.listTools(10000);
    CHECK(tools.size() == 1);
    if (!tools.empty()) {  // guard: CHECK is non-fatal; never index OOB
      CHECK(tools[0].name == "read_file");
      CHECK(tools[0].inputSchema.isObject());
    }
    Json::Value args(Json::objectValue);
    args["path"] = tmpFile;
    const std::string body = c.callTool("read_file", args, 15000);
    CHECK(body.rfind("Error:", 0) != 0);
    CHECK(body.find("stage2 fixture body") != std::string::npos);
    c.shutdown();
    CHECK(!c.alive());
  }

  // 9. dead server: after shutdown, calls error
  {
    mcp::McpClient c("fixture", fixtureArgv(), {}, NEXUS_SOURCE_DIR);
    CHECK(c.connect(10000));
    c.shutdown();
    CHECK(!c.alive());
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("read_file", args, 5000);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("not connected") != std::string::npos);
  }

  // 10. mid-session stall: tools/call times out, child NOT killed,
  // connection still usable for the next request (spec failure
  // semantic 4 — the "(server left running)" path).
  {
    const char* script =
        "import sys,json,threading,time\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    if req.get('method')=='tools/call':\n"
        "        time.sleep(300)  # stall this call; never answer it\n"
        "        continue\n"
        "    if req.get('method')=='tools/list':\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':{'tools':[]}})\n"
        "    else:\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':{}})\n";
    mcp::McpClient c("staller", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 1500);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("timed out") != std::string::npos);
    CHECK(c.alive());  // timed-out call must NOT kill the child
    auto tools = c.listTools(10000);  // connection usable afterwards
    CHECK(tools.empty());
    c.shutdown();
  }

  // 11. notification + garbage interleave before the response
  {
    const char* script =
        "import sys,json\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    send({'jsonrpc':'2.0','method':'notifications/progress','params':{}})\n"
        "    sys.stdout.write('THIS IS NOT JSON\\n'); sys.stdout.flush()\n"
        "    send({'jsonrpc':'2.0','id':req['id'],'result':"
        "{'content':[{'type':'text','text':'payload-11'}]}})\n";
    mcp::McpClient c("noisy", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 10000);
    CHECK(r.find("payload-11") != std::string::npos);
    c.shutdown();
  }

  // 12. id mismatch: wrong-id line skipped; the matching id still completes
  {
    const char* script =
        "import sys,json\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    send({'jsonrpc':'2.0','id':999,'result':{'bogus':True}})\n"
        "    send({'jsonrpc':'2.0','id':req['id'],'result':"
        "{'content':[{'type':'text','text':'payload-12'}]}})\n";
    mcp::McpClient c("mismatch", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 10000);
    CHECK(r.find("payload-12") != std::string::npos);
    c.shutdown();
  }

  // 13. huge line (>1MiB) fails that call fast; the connection survives
  {
    const char* script =
        "import sys,json\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    if req.get('method')=='tools/call':\n"
        "        sys.stdout.write('{\"jsonrpc\":\"2.0\",\"id\":'+str(req['id'])"
        "+',\"result\":\"'+'x'*(2<<20)+'\"}\\n'); sys.stdout.flush()\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':"
        "{'content':[{'type':'text','text':'payload-13'}]}})\n"
        "    else:\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':{}})\n";
    mcp::McpClient c("huge", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 20000);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("1 MiB") != std::string::npos);
    CHECK(c.alive());
    CHECK(c.listTools(20000).empty());  // 'tools' absent -> parsed as none, no Error
    c.shutdown();
  }

  // 10b. stderr firehose must not wedge the client (review I2): a
  // server spamming stderr sustainably during a stalled tools/call —
  // callTool must still return within its budget (nonblocking stderr
  // drain, JobRegistry parity), not loop forever on full 4096-byte reads.
  {
    const char* script =
        "import sys,json,threading,time\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "def spam():\n"
        "    pad='x'*4096\n"
        "    while True: sys.stderr.write(pad); sys.stderr.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    if req.get('method')=='tools/call':\n"
        "        threading.Thread(target=spam,daemon=True).start()\n"
        "        time.sleep(300)\n"
        "        continue\n"
        "    send({'jsonrpc':'2.0','id':req['id'],'result':{}})\n";
    mcp::McpClient c("firehose", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 2500);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("timed out") != std::string::npos);
    c.shutdown();
  }

  // 10c. review M2: server dying right after the initialize response —
  // connect() must report FALSE (the initialized-write failure must not
  // be clobbered into "connected").
  {
    const char* script =
        "import sys,json,os,time\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    os.close(0)\n"  // close the read end BEFORE responding: the
        "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':req['id'],"
        "'result':{}})+'\\n'); sys.stdout.flush()\n"  // client's next
        "    time.sleep(5)\n";  // write is GUARANTEED EPIPE, no race
    mcp::McpClient c("diehard", pyArgv(script), {});
    CHECK(!c.connect(10000));
    c.shutdown();
  }

  // 10d. review M3: a STRING-id response line must be skipped, not
  // consumed as ours; the matching integral id completes the call.
  {
    const char* script =
        "import sys,json\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    if not isinstance(req['id'], int): continue\n"
        "    if req.get('method')=='tools/call':\n"
        "        send({'jsonrpc':'2.0','id':'not-an-int','result':"
        "{'content':[{'type':'text','text':'WRONG-M3'}]}})\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':"
        "{'content':[{'type':'text','text':'RIGHT-M3'}]}})\n"
        "    else:\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':{}})\n";
    mcp::McpClient c("strid", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 10000);
    CHECK(r.find("RIGHT-M3") != std::string::npos);
    CHECK(r.find("WRONG-M3") == std::string::npos);
    c.shutdown();
  }

  // 10e. review M4: first TEXT content block wins, not content[0] — a
  // server returning [image, text] must surface the text.
  {
    const char* script =
        "import sys,json\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    if req.get('method')=='tools/call':\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':{'content':["
        "{'type':'image','data':'AAAA'},"
        "{'type':'text','text':'payload-M4'}]}})\n"
        "    else:\n"
        "        send({'jsonrpc':'2.0','id':req['id'],'result':{}})\n";
    mcp::McpClient c("imgfirst", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 10000);
    CHECK(r.rfind("Error:", 0) != 0);
    CHECK(r.find("payload-M4") != std::string::npos);
    c.shutdown();
  }

  // 10f. review M1 pin: a server that CLOSED its stderr and stalls the
  // call — POLLHUP on the stderr fd must not wedge/spin the wait; the
  // call times out on budget and the connection stays usable.
  {
    const char* script =
        "import sys,json,os,time\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "os.close(2)\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    if req.get('method')=='tools/call':\n"
        "        time.sleep(300)\n"
        "        continue\n"
        "    send({'jsonrpc':'2.0','id':req['id'],'result':{}})\n";
    mcp::McpClient c("quieterr", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 1500);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("timed out") != std::string::npos);
    CHECK(c.listTools(10000).empty());  // connection usable
    c.shutdown();
  }

  // 14. normalizeServerName
  CHECK(mcp::McpClient::normalizeServerName("my-fs.x") == "my-fs_x");
  CHECK(mcp::McpClient::normalizeServerName(std::string(70, 'a')).size() ==
        64);

  // 15. connect timeout: spawns but never handshakes
  {
    mcp::McpClient c("silent", pyArgv("import sys,time\n"
                                      "[sys.stdin.readline() for _ in range(9)]\n"
                                      "time.sleep(300)\n"),
                     {});
    CHECK(!c.connect(1000));
    CHECK(!c.alive());
    c.shutdown();
  }

  // 16. isError:true passthrough gains the Error: prefix
  {
    const char* script =
        "import sys,json\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    send({'jsonrpc':'2.0','id':req['id'],'result':"
        "{'content':[{'type':'text','text':'boom'}],'isError':True}})\n";
    mcp::McpClient c("errsrv", pyArgv(script), {});
    CHECK(c.connect(10000));
    Json::Value args(Json::objectValue);
    const std::string r = c.callTool("anything", args, 10000);
    CHECK(r.rfind("Error:", 0) == 0);
    CHECK(r.find("boom") != std::string::npos);
    c.shutdown();
  }

  // 17. env scrub: NEXUS_* never reaches the child
  {
    ::setenv("NEXUS_TEST_MARKER", "1", 1);
    const char* script =
        "import sys,json,os\n"
        "def send(o): sys.stdout.write(json.dumps(o)+'\\n'); sys.stdout.flush()\n"
        "nexus_keys=';'.join(sorted(k for k in os.environ if k.startswith('NEXUS')))\n"
        "while True:\n"
        "    l=sys.stdin.readline()\n"
        "    if not l: break\n"
        "    req=json.loads(l)\n"
        "    if 'id' not in req: continue\n"
        "    send({'jsonrpc':'2.0','id':req['id'],'result':{'tools':["
        "{'name':nexus_keys,'inputSchema':{}}]}})\n";
    mcp::McpClient c("envcheck", pyArgv(script), {});
    CHECK(c.connect(10000));
    auto tools = c.listTools(10000);
    c.shutdown();
    ::unsetenv("NEXUS_TEST_MARKER");
    // The tool's NAME is the joined NEXUS_* keys the child could see: it
    // must be EMPTY — the scrub removed them all.
    if (!tools.empty()) {
      CHECK(tools[0].name.empty());
    }
  }
}

// ---------------------------------------------------------------------------
// Part C: mcp_servers config + schema + env expansion (Task 3)
// ---------------------------------------------------------------------------

static void testMcpServersConfig() {
  const auto preCwd = std::filesystem::current_path();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);  // schema-active
  const std::string cfgPath =
      (std::filesystem::temp_directory_path() /
       ("mcp_srv_cfg_" + std::to_string(::getpid()) + ".json"))
          .string();

  // 23. full entry parses field-by-field
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{"srv":{
      "command":"npx","args":["-y","pkg"],"env":{"K":"V"},
      "enabled":false,"allow":["read_file"],"timeout_ms":12345}}})"; }
    agent::Config cfg;
    CHECK(agent::loadConfig(cfgPath, "", cfg));
    CHECK(cfg.mcpServers.size() == 1);
    if (!cfg.mcpServers.empty()) {
      const auto& sc = cfg.mcpServers.begin()->second;
      CHECK(sc.command == "npx");
      CHECK(sc.args.size() == 2 && sc.args[1] == "pkg");
      CHECK(sc.env.count("K") == 1 && sc.env.at("K") == "V");
      CHECK(sc.enabled == false);
      CHECK(sc.allow.size() == 1 && sc.allow[0] == "read_file");
      CHECK(sc.timeoutMs == 12345);
    }
  }

  // 24. missing command rejected; wrong-typed args rejected (schema)
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{"srv":{
      "args":["x"]}}})"; }
    agent::Config cfg;
    CHECK(!agent::loadConfig(cfgPath, "", cfg));
  }
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{"srv":{
      "command":"x","args":"not-an-array"}}})"; }
    agent::Config cfg;
    CHECK(!agent::loadConfig(cfgPath, "", cfg));
  }

  // 25. defaults: enabled=true, allow empty, timeout 60000
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{"srv":{
      "command":"/bin/true"}}})"; }
    agent::Config cfg;
    CHECK(agent::loadConfig(cfgPath, "", cfg));
    if (!cfg.mcpServers.empty()) {
      const auto& sc = cfg.mcpServers.begin()->second;
      CHECK(sc.enabled);
      CHECK(sc.allow.empty());
      CHECK(sc.timeoutMs == 60000);
    }
  }

  // 24b. review M12: per-server additionalProperties:false — a typo'd key
  // ("alow") is rejected, not silently meaning "all tools".
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{"srv":{
      "command":"/bin/true","alow":["x"]}}})"; }
    agent::Config cfg;
    CHECK(!agent::loadConfig(cfgPath, "", cfg));
  }
  // 24c. review M12: negative timeout_ms rejected by the schema.
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{"srv":{
      "command":"/bin/true","timeout_ms":-5}}})"; }
    agent::Config cfg;
    CHECK(!agent::loadConfig(cfgPath, "", cfg));
  }

  // 27. empty map loads fine
  {
    { std::ofstream o(cfgPath); o << R"({"mcp_servers":{}})"; }
    agent::Config cfg;
    CHECK(agent::loadConfig(cfgPath, "", cfg));
    CHECK(cfg.mcpServers.empty());
    std::filesystem::remove(cfgPath);
    std::filesystem::current_path(preCwd);
  }
}

// ---------------------------------------------------------------------------
// Part D: McpClientManager — connectAll + registration (Task 4)
// ---------------------------------------------------------------------------

static void testManager() {
  auto tm = loadedToolManager();
  mcp::McpClientManager mgr;

  // 18. one fixture server -> registered + bridgeable end-to-end
  std::map<std::string, agent::McpServerConfig> servers;
  {
    agent::McpServerConfig sc;
    sc.command = std::string(NEXUS_SOURCE_DIR "/build/nexus-agent");
    sc.args = {"--mcp-serve", "--config", fixtureConfigPath()};
    servers["fixture"] = std::move(sc);
  }
  auto rows = mgr.connectAll(servers, tm.get(), 10000, 15000);
  CHECK(rows.size() == 1);
  if (!rows.empty()) {
    CHECK(rows[0].server == "fixture");
    CHECK(rows[0].ok);
    CHECK(rows[0].toolCount == 1);
  }
  {
    Json::Value cat = tm->getToolsJson(false);
    const Json::Value* entry = nullptr;
    for (const auto& t : cat)
      if (t["function"]["name"].asString() ==
          "mcp__fixture__read_file")
        entry = &t;
    CHECK(entry != nullptr);
    if (entry) CHECK((*entry)["function"]["parameters"].isObject());
  }
  {
    Json::Value args(Json::objectValue);
    args["path"] = "/etc/hostname";
    const std::string r = tm->executeTool("mcp__fixture__read_file", args);
    CHECK(r.rfind("Error:", 0) != 0);
  }

  // 19. allowlist filters (glob not exposed by the fixture)
  {
    auto tm2 = loadedToolManager();
    mcp::McpClientManager mgr2;
    std::map<std::string, agent::McpServerConfig> srv2;
    agent::McpServerConfig sc2;
    sc2.command = std::string(NEXUS_SOURCE_DIR "/build/nexus-agent");
    sc2.args = {"--mcp-serve", "--config", fixtureConfigPath()};
    sc2.allow = {"glob"};
    srv2["fixture"] = std::move(sc2);
    auto rows2 = mgr2.connectAll(srv2, tm2.get(), 10000, 15000);
    CHECK(rows2.size() == 1 && rows2[0].ok && rows2[0].toolCount == 0);
    mgr2.shutdownAll();
  }

  // 20. nonexistent command -> ok=false, no crash, continues
  {
    auto tm3 = loadedToolManager();
    mcp::McpClientManager mgr3;
    std::map<std::string, agent::McpServerConfig> srv3;
    agent::McpServerConfig sc3;
    sc3.command = "/nonexistent-binary-xyz";
    srv3["ghost"] = std::move(sc3);
    auto rows3 = mgr3.connectAll(srv3, tm3.get(), 10000, 15000);
    CHECK(rows3.size() == 1 && !rows3[0].ok && rows3[0].toolCount == 0);
    if (!rows3.empty()) CHECK(!rows3[0].reason.empty());
  }

  // 21. same RAW name twice -> second registration rejected, first stays
  {
    auto tm4 = loadedToolManager();
    mcp::McpClientManager mgr4;
    std::map<std::string, agent::McpServerConfig> srv4;
    agent::McpServerConfig a, b;
    a.command = std::string(NEXUS_SOURCE_DIR "/build/nexus-agent");
    a.args = {"--mcp-serve", "--config", fixtureConfigPath()};
    b = a;
    srv4["dupe"] = std::move(a);   // map key collapses; the collision is
    srv4["dupe"] = std::move(b);   // at REGISTRATION: two tools, one name
    auto rows4 = mgr4.connectAll(srv4, tm4.get(), 10000, 15000);
    CHECK(rows4.size() == 1);
    // Registration-level collision: same tool name from the same server
    // twice is impossible via one server; pin the manager's tolerance by
    // re-running connectAll against the SAME tm (duplicate virtual).
    auto rows5 = mgr4.connectAll(srv4, tm4.get(), 10000, 15000);
    // Duplicate registration is a SKIP (connection fine, registration
    // rejected): row stays ok with the skip noted — plan test 21 wording.
    CHECK(rows5.size() == 1 && rows5[0].ok && rows5[0].toolCount == 0);
    if (!rows5.empty()) CHECK(rows5[0].reason.find("skipped") !=
                              std::string::npos);
    CHECK(tm4->isToolLoaded("mcp__dupe__read_file"));  // first stays
    mgr4.shutdownAll();
  }

  // 22. shutdownAll: no orphaned children (Stage-1 test-20 parity).
  // Shutdown the test-18 manager here AND pin its lifetime contract:
  // its registered virtual must answer "Error: ... not connected"
  // after shutdownAll, repeatedly (objects stay valid; no freed state).
  {
    CHECK(tm->isToolLoaded("mcp__fixture__read_file"));
    mgr.shutdownAll();
    Json::Value args(Json::objectValue);
    args["path"] = "/etc/hostname";
    const std::string r1 = tm->executeTool("mcp__fixture__read_file", args);
    const std::string r2 = tm->executeTool("mcp__fixture__read_file", args);
    CHECK(r1.rfind("Error:", 0) == 0);
    CHECK(r1.find("not connected") != std::string::npos);
    CHECK(r2 == r1);
  }
  {
    mcp::McpClientManager mgr5;
    std::map<std::string, agent::McpServerConfig> srv5;
    agent::McpServerConfig sc5;
    sc5.command = std::string(NEXUS_SOURCE_DIR "/build/nexus-agent");
    sc5.args = {"--mcp-serve", "--config", fixtureConfigPath()};
    srv5["fixture"] = std::move(sc5);
    (void)mgr5.connectAll(srv5, tm.get(), 10000, 15000);
    mgr5.shutdownAll();
    int st = 0;
    CHECK(waitpid(-1, &st, WNOHANG) == -1);
  }
}

int main() {
  testVirtualTools();
  testMcpClientProtocol();
  testManager();
  testMcpServersConfig();
  // --- Subagent config knobs (P3 Task 1) -------------------------------------
  {
    const auto pre = std::filesystem::current_path();
    std::filesystem::current_path(NEXUS_SOURCE_DIR);  // schema-active
    const std::string cp =
        (std::filesystem::temp_directory_path() /
         ("subagent_cfg_" + std::to_string(::getpid()) + ".json"))
            .string();

    { std::ofstream o(cp); o << R"({"subagent":{"max_parallel":5,"max_depth":2}})"; }
    agent::Config cfg;
    CHECK(agent::loadConfig(cp, "", cfg));
    CHECK(cfg.subagent.maxParallel == 5);
    CHECK(cfg.subagent.maxDepth == 2);

    { std::ofstream o(cp); o << R"({})"; }
    agent::Config cfg2;
    CHECK(agent::loadConfig(cp, "", cfg2));
    CHECK(cfg2.subagent.maxParallel == 3);  // defaults
    CHECK(cfg2.subagent.maxDepth == 1);

    { std::ofstream o(cp); o << R"({"subagent":{"max_parallel":"x"}})"; }
    { agent::Config bad; CHECK(!agent::loadConfig(cp, "", bad)); }  // type
    { std::ofstream o(cp); o << R"({"subagent":{"max_parallel":0}})"; }
    { agent::Config bad; CHECK(!agent::loadConfig(cp, "", bad)); }  // min
    { std::ofstream o(cp); o << R"({"subagent":{"max_depth":-1}})"; }
    { agent::Config bad; CHECK(!agent::loadConfig(cp, "", bad)); }

    std::filesystem::remove(cp);
    std::filesystem::current_path(pre);
  }

  // 26. expandEnvRefs
  {
    const std::string user = agent::expandEnvRefs("pre-${USER}-post");
    CHECK(user.find("-post") != std::string::npos);
    CHECK(agent::expandEnvRefs("${NEXUS_DEFINITELY_UNSET_XYZ}") == "");
  }

  if (failures > 0) {
    std::printf("mcp_client: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("mcp_client: all tests passed\n");
  return 0;
}

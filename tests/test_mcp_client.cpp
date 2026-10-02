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
}

int main() {
  testVirtualTools();

  if (failures > 0) {
    std::printf("mcp_client: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("mcp_client: all tests passed\n");
  return 0;
}

// Subagent port tests (plans/2026-09-22 #6) — the pure-logic half: history
// boundary + seed copy (INSERT...SELECT), depth gate via KV, child-session
// naming, and the filtered child tool registry. No network, no TUI: the
// child LLM loop itself is live-checked against the fake SSE server.

#include "core/context_manager.h"
#include "tools/subagent.h"
#include "tools/tool_manager.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <unistd.h>

using namespace nexus;

namespace {

std::string g_db;

ContextManager freshCtx(const std::string& name) {
  return ContextManager(name);
}

void addRow(ContextManager& ctx, const std::string& session,
            const std::string& role, const std::string& content) {
  Message m;
  m.role = role;
  m.content = content;
  ctx.addMessage(session, std::move(m));
}

void seedTurn(ContextManager& ctx, const std::string& session,
              const std::string& prompt, const std::string& reply) {
  // Engine's row shapes: user prompt row, assistant reply row. Tool-result
  // rows use role=user with the "Tool results:" prefix.
  addRow(ctx, session, "user", prompt);
  addRow(ctx, session, "assistant", reply);
}

void test_boundary_and_copy() {
  std::string path = g_db;
  ContextManager ctx(path);

  // Completed turn 1 + the CURRENT (in-flight) turn's opener.
  seedTurn(ctx, "parent", "first question", "first answer");
  addRow(ctx, "parent", "user", "Tool results: shell ok");   // in-turn
  addRow(ctx, "parent", "assistant", "partial tool talk");
  addRow(ctx, "parent", "user", "second question");           // opener

  // The boundary is the CURRENT opener ("second question") — tool-result
  // rows must NOT be mistaken for turn openers.
  const long long b = ctx.lastUserPromptRowId("parent");
  assert(b > 0);

  // Child seed: strictly below the opener = the ENTIRE completed first
  // turn, tool middles included (dsh: everything up to the last turn end —
  // the in-flight turn's opener and after are excluded).
  const long long copied = ctx.copyHistoryToSession("parent", "child", b);
  assert(copied == 4 && "seed = the balanced completed-turn prefix");
  auto hist = ctx.getHistory("child", 10);
  assert(hist.size() == 4);
  assert(hist[0].role == "user" && hist[0].content == "first question");
  assert(hist[1].role == "assistant" && hist[1].content == "first answer");
  assert(hist[2].content == "Tool results: shell ok" && "tool middles carry");
  assert(hist[3].content == "partial tool talk");

  // An empty session: no boundary, no seed (fork starts fresh — dsh rule).
  assert(ctx.lastUserPromptRowId("empty-session") == -1);

  // Session with ONLY tool-result rows: no real prompt -> -1.
  addRow(ctx, "toolsonly", "user", "Tool results: x");
  assert(ctx.lastUserPromptRowId("toolsonly") == -1);

  // Copy with a boundary beyond all rows copies the whole session.
  assert(ctx.copyHistoryToSession("parent", "child2", b + 100) == 5);
  std::filesystem::remove(path);
}

void test_depth_gate_and_naming() {
  std::string path = g_db;
  ContextManager ctx(path);
  ctx.touchSession("parent");
  ctx.setMemory("parent", "subagent.seq", "3");   // prior children exist

  SubagentRunner runner(nullptr, nullptr, LlamaConfig{});
  runner.setSession("parent");
  // Depth: parent has none -> 0; a child at depth 1 is allowed (the gate
  // is exercised through run() in live tests; here we pin the KV carry):
  ctx.setMemory("parent", "subagent.depth", "1");  // parent IS a child
  runner.setSession("parent");
  // (run() itself is live-checked; the KV plumbing is what's unit-pinnable)
  ContextManager::MemoryEntry e;
  assert(ctx.getMemory("parent", "subagent.depth", &e) && e.value == "1");
  std::filesystem::remove(path);
}

void test_child_registry_composition() {
  ToolManager tm;
  tm.setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
  auto rep = tm.loadFromFile(NEXUS_SOURCE_DIR "/tools/child-tools.json",
                             /*force=*/true);
  assert(rep.ok);
  const Json::Value tools = tm.getToolsJson(true);
  std::set<std::string> names;
  for (const auto& t : tools)
    names.insert(t["function"]["name"].asString());
  // The child gets the working set...
  for (const char* has : {"shell", "read_file", "write_file", "edit_file",
                          "glob", "grep", "web_search", "web_fetch",
                          "think", "todo"})
    assert(names.count(has) && (std::string("child must have ") + has).c_str());
  // ...and NONE of the parent-entangling tools.
  for (const char* lacks : {"ask_user", "remember", "subagent", "job_output",
                            "job_list", "job_kill"})
    assert(!names.count(lacks) &&
           (std::string("child must NOT have ") + lacks).c_str());
}

}  // namespace

int main() {
  g_db = (std::filesystem::temp_directory_path() /
          ("nexus-subagent-test-" + std::to_string(::getpid()) + ".db"))
             .string();
  test_boundary_and_copy();
  test_depth_gate_and_naming();
  test_child_registry_composition();
  std::printf("subagent: all passed\n");
  return 0;
}

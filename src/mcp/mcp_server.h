#ifndef NEXUS_MCP_SERVER_H
#define NEXUS_MCP_SERVER_H

// Stage-1 outbound MCP server (plans/2026-09-30-mcp-bridge-stage1-design.md).
//
// Speaks the Model Context Protocol over newline-delimited JSON-RPC 2.0:
// initialize (version negotiation), notifications/initialized, tools/list,
// tools/call, ping. The tool surface is a curated subset of the ToolManager's
// loaded plugins (the dlopen path is shared with the TUI host — one
// manifest, one validation path, zero drift).
//
// Contract:
//   - SINGLE-THREADED. handleLine (and run, see .cpp) must all be called
//     from the same thread — the serve entry point is a serial loop, and
//     JobRegistry is worker-thread-only (that thread is this one).
//   - handleLine is a pure function of (line, server state): it performs
//     NO I/O. Callers own stdin/stdout; run() is the loop that wires
//     handleLine to them.
//   - stdout MUST carry only protocol responses — everything else
//     (warnings, dropped names, tool stderr) goes to the per-run log.
//   - tm_ must already be loadFromFile'd before construction (the surface
//     filter validates expose names against the loaded manifest).
//   - Lifetime: the ToolManager must outlive this object; both are
//     typically owned by the serve-mode entry in main.cpp.

#include <csignal>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nexus {
class JobRegistry;
class SkillManager;
class ToolManager;
}

namespace mcp {

class McpServer {
 public:
  // Curated default surface (14 tools). Actor-coupled plugins stay
  // internal: ask_user (blocks on TUI keystrokes), self_prompt (feeds
  // the TUI turn loop), skill/subagent (session/actor-scoped).
  // `remember` is INCLUDED (2026-11-01, the external-client bridge): it
  // reads/writes the agent_memory KV — the serve host hands the plugin the
  // same ContextManager the TUI writes (see main.cpp's serve entry).
  // (`history` was REMOVED — the operator's 2026-12-07 ruling: the tool was
  // never used, the model had no way to reach it in practice, and it was
  // the crash trigger. The transcript is read through the resume/replay
  // path and the `subagent` status surface, not through a DB query tool.)
  static const std::vector<std::string>& defaultExpose();

  // exposeList REPLACES the default surface when non-empty. Names not in
  // the loaded manifest are dropped with a per-run log warning (not fatal).
  explicit McpServer(std::shared_ptr<nexus::ToolManager> tm,
                     const std::vector<std::string>& exposeList);

  // The serve loop: reads ndjson lines from `in` until EOF or
  // setStopRequested(), answers each request line on `out` (one JSON
  // object per line, flushed), pumps the JobRegistry at every request
  // boundary, and at exit kills + reaps any live jobs (JobRegistry
  // killAll is blocking). Lines larger than 1 MiB are drained and
  // answered -32600 (memory fence). Returns the process exit code (0).
  // NOTE: a stop request arriving while blocked on a read with no
  // inbound data is honored at the next line boundary — stdin EOF is
  // the primary shutdown path (stdio MCP clients close stdin first).
  int run(std::istream& in, std::ostream& out);

  // Marks the loop for exit; safe to call from a signal handler
  // (writes a volatile sig_atomic_t).
  void setStopRequested() { stopRequested_ = 1; }

  // Handle one ndjson line. Returns the serialized JSON-RPC response
  // (compact, WITHOUT trailing newline) for requests, or std::nullopt for
  // notifications and unknown notifications. Never throws; malformed
  // input yields a -32600 response (id null). Requests arriving before
  // initialize are refused with -32002 (see .cpp).
  std::optional<std::string> handleLine(const std::string& line);

  bool initialized() const { return initialized_; }

 private:
  std::shared_ptr<nexus::ToolManager> tm_;
  std::vector<std::string> exposed_;  // effective surface, sorted
  bool initialized_ = false;
  volatile std::sig_atomic_t stopRequested_ = 0;
  std::shared_ptr<nexus::JobRegistry> jobs_;
  std::shared_ptr<nexus::SkillManager> skills_;
};

}  // namespace mcp

#endif  // NEXUS_MCP_SERVER_H

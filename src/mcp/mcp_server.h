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

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nexus {
class ToolManager;
}

namespace mcp {

class McpServer {
 public:
  // Curated default surface (13 tools). Actor-coupled plugins stay
  // internal: ask_user (blocks on TUI keystrokes), self_prompt (feeds the
  // TUI turn loop), skill/subagent/remember (session/actor-scoped).
  static const std::vector<std::string>& defaultExpose();

  // exposeList REPLACES the default surface when non-empty. Names not in
  // the loaded manifest are dropped with a per-run log warning (not fatal).
  explicit McpServer(std::shared_ptr<nexus::ToolManager> tm,
                     const std::vector<std::string>& exposeList);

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
};

}  // namespace mcp

#endif  // NEXUS_MCP_SERVER_H

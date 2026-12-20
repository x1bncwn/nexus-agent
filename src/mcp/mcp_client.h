#ifndef NEXUS_MCP_CLIENT_H
#define NEXUS_MCP_CLIENT_H

// Stage-2 inbound MCP client (plans/2026-10-01-mcp-bridge-stage2-design.md).
//
// McpClient = one external stdio MCP server child process; McpClientManager
// = eager connectAll + virtual-tool registration into the ToolManager.
//
// Contract:
//   - SINGLE-THREADED-BY-CONVENTION (like JobRegistry's worker-thread-only
//     note): all methods run on the caller's thread. Spawn + handshake +
//     registration happen on the main thread at Agent startup BEFORE the
//     worker spawns; tools/call dispatch happens on the worker inside
//     ToolManager::executeTool via the registered closure. No internal
//     threads anywhere.
//   - Spawn discipline: fork + execvp with an argv array ONLY — never
//     system()/sh -c (the shell-plugin security boundary). Child env =
//     parent env minus NEXUS_* entries, overlaid with `envOverrides`
//     (${VAR} references already expanded by the caller).
//   - PRECONDITION: connect() must run BEFORE the process has spawned any
//     thread (fork of a threaded process is async-signal-unsafe even with
//     the malloc-free child path — inherited arena locks can deadlock).
//     The Agent ctor satisfies this: connectAll on main, worker spawns
//     after.
//   - Framing: ndjson JSON-RPC 2.0 on the child's stdin/stdout (the
//     mirror of our Stage-1 server). One request in flight at a time;
//     responses matched by id; unsolicited/notification/garbage lines
//     are skipped + logged. Reads capped at 1 MiB per line (drain, no
//     memory blowout).
//   - Failure convention: every failure path returns/produces strings
//     prefixed "Error: ..." (the model-facing convention).
//   - Lifetime: clients are owned by McpClientManager. shutdown() is
//     idempotent; the destructor shuts down if still connected. A
//     dispatcher call after shutdownAll() returns "Error: ... not
//     connected", never UB — client state stays valid until manager
//     destruction.

#include "core/json_util.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace agent {
struct McpServerConfig;
}

namespace nexus {
class ToolManager;
}

namespace mcp {

class McpClient {
 public:
  McpClient(std::string serverName, std::vector<std::string> argv,
            std::map<std::string, std::string> envOverrides,
            std::string workdir = "");
  ~McpClient();  // shutdown() if still connected

  McpClient(const McpClient&) = delete;
  McpClient& operator=(const McpClient&) = delete;

  // Spawn + initialize + notifications/initialized, all bounded by
  // connectTimeoutMs. False on any failure (client then unusable; call
  // shutdown() before discarding).
  bool connect(int connectTimeoutMs);

  struct ToolDef {
    std::string name;  // RAW server-side tool name
    std::string description;
    /// JSON-Schema, model-facing verbatim. A Document (not a bare Value):
    /// it owns its tree, and Document is move-only so a ToolDef never
    /// aliases the response it was parsed from.
    rapidjson::Document inputSchema;
  };

  std::vector<ToolDef> listTools(int timeoutMs);

  // tools/call on the owning server. Returns the first text content
  // block's text; isError:true responses map to "Error:"-prefixed text.
  // "Error: ..." on timeout, death, or protocol failure. A timed-out
  // call does NOT kill the child.
  std::string callTool(const std::string& name,
                       const rapidjson::Value& args, int timeoutMs);

  bool alive();       // child process up (pre- or post-handshake)
  void shutdown();  // stdin EOF, TERM, 2s KILL grace, reap (idempotent)

  const std::string& name() const { return name_; }  // RAW server name

  // "my-fs.x" -> "my-fs_x"; segment truncated to 64 chars. Internal to
  // tool names — operator-facing rows/logs always use the RAW name.
  static std::string normalizeServerName(const std::string& raw);

 private:
  // Internals (all caller-thread; no locking — single-threaded-by-
  // convention per the class contract).
  static int64_t nowMs();
  bool writeLine(const std::string& line);
  // One line from the child's stdout. False on EOF/death; timedOut when
  // the budget expired; oversized when the line exceeded 1 MiB (rest
  // drained — the connection stays in frame).
  bool readLine(int timeoutMs, bool* timedOut, bool* oversized,
                std::string* out);
  // One serial JSON-RPC exchange: send, skip unsolicited/mismatched
  // lines, match the id. ok=false fills `error` with an "Error: ..." text.
  bool request(const std::string& method, const rapidjson::Value& params,
               int timeoutMs, rapidjson::Document* result,
               std::string* error);

  std::string name_;
  std::vector<std::string> argv_;
  std::map<std::string, std::string> envOverrides_;
  std::string workdir_;
  int childPid_ = -1;
  int stdinFd_ = -1;
  int stdoutFd_ = -1;
  int stderrFd_ = -1;
  int nextRequestId_ = 1;
  bool connected_ = false;
  std::string lineBuf_;     // partial stdout bytes between readLine calls
  bool overBudget_ = false; // lineBuf_ hit the cap: drain to newline
  std::string stderrTail_;  // capped child-stderr tail (logged at shutdown)
};

// One entry per configured server after connectAll (operator-facing: RAW
// name in rows/logs).
struct ConnResult {
  std::string server;
  bool ok = false;
  int toolCount = 0;
  std::string reason;
};

class McpClientManager {
 public:
  // Eager, sequential, per-server bounded. Registers every allowlisted
  // tool into tm as a virtual under mcp__<normalized>__<tool>. Never
  // throws; never fatal — failures land in the returned rows.
  std::vector<ConnResult> connectAll(
      const std::map<std::string, agent::McpServerConfig>& servers,
      nexus::ToolManager* tm, int connectTimeoutMs, int defaultCallTimeoutMs);

  void shutdownAll();  // staged kill + reap every live child
  bool empty() const { return clients_.empty(); }

 private:
  std::vector<std::unique_ptr<McpClient>> clients_;
};

}  // namespace mcp

#endif  // NEXUS_MCP_CLIENT_H

// Stage-2 inbound MCP client implementation — see mcp_client.h for the
// contract. Bodies land with their owning tests (Task 2: protocol; Task 4:
// manager). This TU exists from Task 1 so the test harness's TU set never
// churns.

#include "mcp/mcp_client.h"

namespace mcp {

McpClient::McpClient(std::string serverName, std::vector<std::string> argv,
                     std::map<std::string, std::string> envOverrides,
                     std::string workdir)
    : name_(std::move(serverName)),
      argv_(std::move(argv)),
      envOverrides_(std::move(envOverrides)),
      workdir_(std::move(workdir)) {}

McpClient::~McpClient() { shutdown(); }

bool McpClient::connect(int /*connectTimeoutMs*/) { return false; }

std::vector<McpClient::ToolDef> McpClient::listTools(int /*timeoutMs*/) {
  return {};
}

std::string McpClient::callTool(const std::string& /*name*/,
                                const Json::Value& /*args*/,
                                int /*timeoutMs*/) {
  return "Error: MCP client not connected";
}

bool McpClient::alive() const { return connected_ && childPid_ > 0; }

void McpClient::shutdown() {}

std::string McpClient::normalizeServerName(const std::string& raw) {
  std::string out;
  for (const char c : raw) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    out.push_back(ok ? c : '_');
  }
  if (out.size() > 64) out.resize(64);
  return out;
}

std::vector<ConnResult> McpClientManager::connectAll(
    const std::map<std::string, agent::McpServerConfig>& /*servers*/,
    nexus::ToolManager* /*tm*/, int /*connectTimeoutMs*/,
    int /*defaultCallTimeoutMs*/) {
  return {};
}

void McpClientManager::shutdownAll() {}

}  // namespace mcp

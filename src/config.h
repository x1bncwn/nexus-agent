#ifndef AGENT_CONFIG_H
#define AGENT_CONFIG_H

// config.json → LlamaConfig loader. Provider blocks are the `inference`
// section shape.

#include <string>
#include <vector>

#include "core/llama_client.h"

namespace agent {

struct Config {
  nexus::LlamaConfig llama;
  std::string systemPrompt;
  std::string dbPath = "nexus-agent.db";
  // Tool-plugin manifest + library dir (the ONLY tool path — qt-irc
  // tool_manager port). Defaults resolve from the working directory.
  std::string toolsConfigPath = "tools/tools.json";
  std::string toolsLibDir = "tools/lib";
  std::string theme = "claude";  // friendly name → nexus::themeFromName
  // MCP serve-mode surface (Stage 1 outbound): when non-empty, REPLACES
  // the curated default tool list exposed over --mcp-serve (see
  // plans/2026-09-30-mcp-bridge-stage1-design.md). Empty = defaults.
  std::vector<std::string> mcpExpose;
};

// Load `path`, then apply `overlayPath` on top when it exists (overlay is
// where live keys go — the committed file stays key-free). Returns false
// with a logged reason on parse/validation failure.
bool loadConfig(const std::string& path, const std::string& overlayPath, Config& out);

}  // namespace agent

#endif  // AGENT_CONFIG_H

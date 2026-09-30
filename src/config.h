#ifndef AGENT_CONFIG_H
#define AGENT_CONFIG_H

// config.json → LlamaConfig loader. Provider blocks are the `inference`
// section shape.

#include <string>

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
};

// Load `path`, then apply `overlayPath` on top when it exists (overlay is
// where live keys go — the committed file stays key-free). Returns false
// with a logged reason on parse/validation failure.
bool loadConfig(const std::string& path, const std::string& overlayPath, Config& out);

}  // namespace agent

#endif  // AGENT_CONFIG_H

#ifndef AGENT_CONFIG_H
#define AGENT_CONFIG_H

// config.json → LlamaConfig loader. Provider blocks are the `inference`
// section shape.

#include <map>
#include <string>
#include <vector>

#include <rapidjson/document.h>

#include "core/llama_client.h"

namespace agent {

// One configured external MCP server (config key = RAW name; logs and
// rows use it — normalization is internal to tool names).
struct McpServerConfig {
  std::string command;                     // REQUIRED (schema-enforced)
  std::vector<std::string> args;
  std::map<std::string, std::string> env;  // ${VAR} expanded at spawn
  bool enabled = true;
  std::vector<std::string> allow;          // empty = all tools
  int timeoutMs = 60000;                    // per tools/call budget
};

/// Subagent runtime knobs (P3 parallel children): maxParallel bounds
/// concurrent child streams (waves above it); maxDepth is the delegation
/// depth cap (replaces the hardcoded default-1).
struct SubagentConfig {
  /// The concurrent children bound (the operator's 2026-12-13 ruling:
  /// eight — the waves above it queue the rest).
  int maxParallel = 8;
  int maxDepth = 1;
};

struct Config {
  nexus::LlamaConfig llama;
  std::string systemPrompt;
  std::string dbPath = "nexus-agent.db";

  /// Permission gate (2026-10-13, the unauthorized-edit incident). Modes:
  ///   "ask"    — every gated call prompts (default)
  ///   "session" — the FIRST approval per tool name grants the rest of the
  ///              session; denials re-ask next call
  ///   "yolo"   — no gating at all
  /// gatedTools names the tools the mode applies to (write-class by
  /// default). Empty list = ungated regardless of mode.
  std::string permissionMode = "ask";
  std::vector<std::string> permissionGatedTools = {"edit_file", "write_file",
                                                   "patch"};
  // Tool-plugin manifest + library dir (the ONLY tool path — qt-irc
  // tool_manager port). Defaults resolve from the working directory.
  std::string toolsConfigPath = "tools/tools.json";
  std::string toolsLibDir = "tools/lib";
  std::string theme = "claude";  // friendly name → nexus::themeFromName
  // MCP serve-mode surface (Stage 1 outbound): when non-empty, REPLACES
  // the curated default tool list exposed over --mcp-serve (see
  // plans/2026-09-30-mcp-bridge-stage1-design.md). Empty = defaults.
  std::vector<std::string> mcpExpose;

  // MCP inbound servers (Stage 2): external stdio MCP servers this agent
  // connects to at startup; their tools register as
  // mcp__<normalized-server>__<tool> virtuals. Empty = none.
  std::map<std::string, McpServerConfig> mcpServers;
  SubagentConfig subagent;

  // Web-search API key (the web_search plugin needs it). Config-first:
  // the overlay (config.local.json, gitignored) carries the live key;
  // the env var SERPER_API_KEY is the documented fallback. Empty = the
  // tool reports "no key configured" instead of silently failing.
  std::string webSearchApiKey;
};

// Expand ${VAR} references from the current environment; unset -> empty
// (Claude Code envExpansion parity). Test-visible.
std::string expandEnvRefs(const std::string& in);

// Load `path`, then apply `overlayPath` on top when it exists (overlay is
// where live keys go — the committed file stays key-free). Returns false
// with a logged reason on parse/validation failure.
bool loadConfig(const std::string& path, const std::string& overlayPath, Config& out);

/// Validate a config object against schemas/config.schema.json — THE gate
/// the loader runs; the /config save path reuses it so a staged write can
/// never bypass it. Returns true when valid; on failure `err` (when given)
/// names the first violation (the JSON pointer + the description — the
/// caller surfaces the offending knob and blocks the save). A missing
/// schema file degrades to structural-only validation (true). Caller's
/// thread (the /config save runs it on the UI thread).
bool validateAgainstSchema(const rapidjson::Value& merged,
                           std::string* err = nullptr);

}  // namespace agent

#endif  // AGENT_CONFIG_H

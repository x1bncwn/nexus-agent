#ifndef NEXUS_NATIVE_TOOL_H
#define NEXUS_NATIVE_TOOL_H

// Native tool interface for nexus-agent: a plain C++ virtual base. Tools are
// compiled into the binary — no hot-swapping needed for a coding agent.

#include <json/json.h>
#include <memory>
#include <string>

namespace nexus {

class ContextManager;

class NativeTool {
public:
  virtual ~NativeTool() = default;

  virtual std::string name() const = 0;
  virtual std::string description() const = 0;
  // JSON Schema for the `arguments` object the model must emit.
  virtual Json::Value parametersSchema() const = 0;
  // All tools are available to the operator.
  virtual bool adminOnly() const { return false; }

  // Execute with validated args; returns the tool result as a string
  // (plain text or JSON envelope — the LLM sees it verbatim).
  virtual std::string execute(const Json::Value& args) = 0;

  // Called once at registration when a ContextManager is present. Tools
  // that don't need persistence ignore it.
  virtual void setContext(std::shared_ptr<ContextManager>) {}
};

}  // namespace nexus

#endif  // NEXUS_NATIVE_TOOL_H

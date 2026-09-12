#ifndef NEXUS_TOOLS_AGENT_TOOLS_H
#define NEXUS_TOOLS_AGENT_TOOLS_H

// Typed handles to the two interactive tools that tie the agent loop to
// the surrounding UI + persistence without going through a C++ vtable
// for the lambdas themselves.
//
//  - AskUserTool: model asks a question, answer returns from a blocking
//    handler (UI prompt, CLI readline, or a programmed mock in tests)
//  - RememberTool: persistent session-scoped key/value memories
//
// Callers use ToolManager::getToolInstance(name) to grab the raw
// NativeTool; then look up the concrete type through these wrappers.

#include <future>
#include <memory>
#include <mutex>
#include <string>

#include "core/tool_manager.h"   // ToolManager::getToolInstance
#include "native_tool.h"

namespace nexus {

// JSON schema helpers shared across tool registrations. Not exported —
// callers include this file and get the weather.
inline Json::Value strSchema(const std::string& desc) {
  Json::Value s;
  s["type"] = "string";
  s["description"] = desc;
  return s;
}
inline Json::Value objSchema(Json::Value props, Json::Value required) {
  Json::Value s;
  s["type"] = "object";
  s["properties"] = std::move(props);
  s["required"] = std::move(required);
  s["additionalProperties"] = false;
  return s;
}
inline Json::Value arrOf(std::initializer_list<const char*> items) {
  Json::Value a(Json::arrayValue);
  for (const char* s : items) a.append(s);
  return a;
}

// AskUserTool: block and ask the operator. no handler → answer = "" so the
// model sees `(no answer)` and can retry/continue without stalling forever
class AskUserTool : public NativeTool {
 public:
  std::string name() const override { return "ask_user"; }
  std::string description() const override {
    return "Ask the operator a question and wait for the answer. Arg: "
           "{\"question\": string}. Use sparingly — a paused agent is "
           "blocked.";
  }
  Json::Value parametersSchema() const override {
    Json::Value props;
    props["question"] = strSchema("question to ask the user (plain text)");
    return objSchema(std::move(props), arrOf({"question"}));
  }
  // Called once by the owning Agent at construction. The lambda is invoked
  // from the agent worker thread with the question text; it MUST block until
  // the answer is available and MUST be thread-safe (the caller serializes
  // calls).
  void setAskHandler(std::function<std::string(const std::string&)> fn) {
    std::lock_guard<std::mutex> lk(m_);
    ask_ = std::move(fn);
  }
  std::string execute(const Json::Value& args) override {
    const auto q = (args.isMember("question") && args["question"].isString())
                       ? args["question"].asString()
                       : "";
    if (q.empty()) return "Error: empty question";
    std::function<std::string(const std::string&)> handler;
    {
      std::lock_guard<std::mutex> lk(m_);
      handler = ask_;
    }
    if (!handler) {
      // No registered answer path — treat as a non-answer but allow the
      // call to complete.
      return "(no user interface registered — the question went unanswered)";
    }
    return handler(q);
  }

 private:
  std::mutex m_;
  std::function<std::string(const std::string&)> ask_;
};

// RememberTool: session-scoped key/value memory. Schema is small:
// {action: set|get|list|clear, key?, value?}
class RememberTool : public NativeTool {
 public:
  std::string name() const override { return "remember"; }
  std::string description() const override {
    return "Write the current session's memories are where the model tucks "
           "durable facts the TUI/session start re-injects. Args: "
           "{action: set|get|list|clear, key?, value?}";
  }
  Json::Value parametersSchema() const override {
    Json::Value props;
    {
      Json::Value s; s["type"] = "string";
      Json::Value e(Json::arrayValue);
      e.append("set"); e.append("get"); e.append("list"); e.append("clear");
      s["enum"] = e;
      s["description"] = "set|get|list|clear";
      props["action"] = s;
    }
    props["key"] = strSchema("memory key (needed for set/get/clear)");
    props["value"] = strSchema("memory value (needed for set)");
    Json::Value required(Json::arrayValue);
    return objSchema(std::move(props), std::move(required));
  }
  void setContext(std::shared_ptr<ContextManager> ctx) override {
    ctx_ = std::move(ctx);
  }
  void setSessionScope(const std::string& scope) { sessionScope_ = scope; }
  std::string execute(const Json::Value& args) override {
    if (!ctx_) return "Error: no persistence layer";
    const std::string action =
        args.isMember("action") && args["action"].isString()
            ? args["action"].asString() : "list";
    const std::string key =
        args.isMember("key") && args["key"].isString()
            ? args["key"].asString() : "";
    const std::string value =
        args.isMember("value") && args["value"].isString()
            ? args["value"].asString() : "";
    const std::string scope =
        sessionScope_.empty() ? "main" : sessionScope_;
    if (action == "set") {
      if (key.empty() || value.empty()) return "Error: set needs key+value";
      ctx_->setMemory(scope, key, value);
      return "remembered " + key + " = " + value;
    }
    if (action == "get") {
      if (key.empty()) return "Error: get needs key";
      ContextManager::MemoryEntry e;
      if (!ctx_->getMemory(scope, key, &e)) return "(no memory '" + key + "')";
      return e.value;
    }
    if (action == "clear") {
      if (key.empty()) return "Error: clear needs key";
      return ctx_->deleteMemory(scope, key) ? "cleared " + key
                                            : "(no memory '" + key + "')";
    }
    if (action == "list") {
      auto rows = ctx_->listMemories(scope, 64);
      if (rows.empty()) return "(no memories)";
      std::string out;
      for (const auto& r : rows) out += r.key + "\t" + r.value + "\n";
      return out;
    }
    return "Error: unknown action " + action;
  }
 private:
  std::shared_ptr<ContextManager> ctx_;
  std::string sessionScope_ = "main";
};

// One-line fetch helpers for our side wiring
inline AskUserTool* getAskUserTool(ToolManager& tm) {
  return dynamic_cast<AskUserTool*>(tm.getToolInstance("ask_user"));
}
inline RememberTool* getRememberTool(ToolManager& tm) {
  return dynamic_cast<RememberTool*>(tm.getToolInstance("remember"));
}

}  // namespace nexus

#endif  // NEXUS_TOOLS_AGENT_TOOLS_H

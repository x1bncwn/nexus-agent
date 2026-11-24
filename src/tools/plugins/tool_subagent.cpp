// subagent tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "tools/subagent.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <filesystem>
#include <functional>
#include <optional>

#include <curl/curl.h>

#include <json/json.h>
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

std::shared_ptr<nexus::SubagentRunner> g_runner;

using namespace nexus;  // schema helpers + policy types
class SubagentTool {
 public:
  std::string execute(const Json::Value& args) {
    if (!args.isMember("description") || !args["description"].isString() ||
        !args.isMember("prompt") || !args["prompt"].isString())
      return "Error: description and prompt parameters required";
    if (!g_runner) return "Error: subagent runtime unavailable";
    const std::string model =
        args.isMember("model") && args["model"].isString()
            ? args["model"].asString() : std::string();
    // BACKGROUND spawn (the 2026-10-26 plan, Task 2/3): the child is
    // registered and driven by the registry's pump — the tool returns
    // IMMEDIATELY and the child settles later as a notice. The parent's
    // turn closes while the child keeps working.
    const bool background = args.isMember("background") &&
                            args["background"].isBool() &&
                            args["background"].asBool();
    std::string err;
    if (background) {
      SubagentRunner::ChildRequest req;
      req.description = args["description"].asString();
      req.prompt = args["prompt"].asString();
      req.model = model;
      // The BACKGROUND flag rides the request: the lane's events carry it,
      // and the parent's transcript paints the "↳ <desc> — running"
      // affordance row for a background child (a foreground child keeps
      // the parent's inline rows instead).
      req.background = true;
      // THE PER-CHILD BODY (the 2026-11-22 bundle, Task 4): runBackground
      // returns ONE body per child ✓ — the plugin launches exactly ONE
      // child ✓, so its body is that child's own ✓ (its description + its
      // session + the notification promise ✓).
      const auto results = g_runner->runBackground({req}, err);
      if (results.empty()) return "Error: " + err;
      return results.front().body;
    }
    const std::string result = g_runner->run(args["description"].asString(),
                                      args["prompt"].asString(), model, err);
    if (result.empty()) return "Error: " + err;
    return result;
  }
};

}  // namespace

namespace {
}  // namespace

extern "C" void tool_set_subagent_runner(std::shared_ptr<nexus::SubagentRunner> runner) {
  g_runner = std::move(runner);
}

extern "C" std::string tool_execute(const Json::Value& args) {
  return SubagentTool().execute(args);
}

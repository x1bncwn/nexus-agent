// think tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"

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

using namespace nexus;  // schema helpers + policy types
class ThinkTool {
 public:
  std::string execute(const Json::Value& args) {
    const std::string t =
        args.isMember("thought") && args["thought"].isString()
            ? args["thought"].asString() : "";
    if (t.empty()) return "Error: empty thought";
    Logger::log("[think] len=" + std::to_string(t.size()), Logger::DEBUG,
                "tools");
    return "noted.";
  }
};

}  // namespace

extern "C" std::string tool_execute(const Json::Value& args) {
  return ThinkTool().execute(args);
}

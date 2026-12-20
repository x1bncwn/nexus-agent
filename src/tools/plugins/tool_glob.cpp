// glob tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "fs_walk.h"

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

#include "core/json_util.h"
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

using namespace nexus;  // schema helpers + policy types
class GlobTool {
public:
  std::string execute(const rapidjson::Value& args) {
    if (!args.IsObject() || !args.HasMember("pattern") ||
        !args["pattern"].IsString())
      return "Error: `pattern` required";
    const std::string pattern = getString(args, "pattern");
    fs::path root = args.HasMember("root") && args["root"].IsString()
                        ? fs::path(getString(args, "root"))
                        : fs::path(".");
    auto files = walkFiles(root);

    // Translate shell pattern to regex: ** -> .* (crosses '/'), * -> [^/]*,
    // ? -> [^/], escape everything else.
    std::string rx = "^";
    for (std::size_t i = 0; i < pattern.size(); ++i) {
      char ch = pattern[i];
      if (ch == '*') {
        if (i + 1 < pattern.size() && pattern[i + 1] == '*') {
          rx += ".*";
          ++i;
          if (i + 1 < pattern.size() && pattern[i + 1] == '/') ++i;  // fold **/
        } else {
          rx += "[^/]*";
        }
      } else if (ch == '?') rx += "[^/]";
      else if (std::string(".+(){}|^$\\[]").find(ch) != std::string::npos) {
        rx += '\\'; rx += ch;
      } else rx += ch;
    }
    rx += '$';
    std::regex re(rx);

    int count = 0;
    std::string out;
    for (const auto& p : files) {
      std::string rel = fs::relative(p, root).generic_string();
      if (rel.empty()) rel = p.generic_string();
      if (std::regex_match(rel, re) ||
          std::regex_match(p.generic_string(), re)) {
        out += rel + "\n";
        if (++count >= 200) { out += "...(capped at 200)\n"; break; }
      }
    }
    return count ? out : "No matches for pattern: " + pattern;
  }
};

}  // namespace

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return GlobTool().execute(args);
}

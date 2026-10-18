// grep tool plugin — the ONLY tool path is dynamic (tool_abi.h +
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

#include <json/json.h>
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

using namespace nexus;  // schema helpers + policy types
class GrepTool {
public:
  std::string execute(const Json::Value& args) {
    if (!args.isMember("pattern") || !args["pattern"].isString())
      return "Error: `pattern` required";
    std::regex re;
    try {
      re.assign(args["pattern"].asString());
    } catch (const std::regex_error& e) {
      return std::string("Error: bad regex: ") + e.what();
    }
    fs::path root = args.isMember("root") && args["root"].isString()
                        ? fs::path(args["root"].asString())
                        : fs::path(".");
    std::optional<std::regex> fileFilter;
    if (args.isMember("glob") && args["glob"].isString()) {
      // Reuse glob translation via GlobTool's approach on basenames only.
      std::string g = args["glob"].asString();
      std::string rx = "^";
      for (char ch : g) {
        if (ch == '*') rx += "[^/]*";
        else if (ch == '?') rx += "[^/]";
        else if (std::string(".+(){}|^$\\[]").find(ch) != std::string::npos) {
          rx += '\\'; rx += ch;
        } else rx += ch;
      }
      rx += '$';
      fileFilter.emplace(rx);
    }

    auto files = walkFiles(root);
    int matches = 0;
    std::string out;
    for (const auto& p : files) {
      if (fileFilter &&
          !std::regex_match(p.filename().generic_string(), *fileFilter))
        continue;
      std::ifstream f(p, std::ios::binary);
      if (!f.is_open()) continue;
      // BINARY DETECTION (grep's own rule, content-decided — NO name or
      // extension lists): a NUL byte in the leading chunk means not-text.
      // Binary content is NEVER dumped into the transcript (the live
      // corruption: grep over a SQLite db painted raw page bytes). At
      // most ONE "Binary file matches" line per file, matching upstream
      // grep's semantics.
      {
        std::string probe(8192, '\0');
        f.read(probe.data(), (std::streamsize)probe.size());
        probe.resize((size_t)f.gcount());
        if (probe.find('\0') != std::string::npos) {
          if (std::regex_search(probe, re)) {
            out += "Binary file " + p.generic_string() + " matches\n";
            if (++matches >= 200) {
              out += "...(capped at 200 matches)\n";
              return out;
            }
          }
          continue;
        }
        f.clear();
        f.seekg(0);
      }
      std::string line;
      int lineno = 0;
      while (std::getline(f, line)) {
        ++lineno;
        if (std::regex_search(line, re)) {
          out += p.generic_string() + ":" + std::to_string(lineno) + ":" +
                 line + "\n";
          if (++matches >= 200) {
            out += "...(capped at 200 matches)\n";
            return out;
          }
        }
      }
    }
    return matches ? out : "No matches for pattern: " + args["pattern"].asString();
  }
};

}  // namespace

extern "C" std::string tool_execute(const Json::Value& args) {
  return GrepTool().execute(args);
}

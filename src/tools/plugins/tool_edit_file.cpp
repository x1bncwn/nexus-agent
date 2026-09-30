// edit_file tool plugin — the ONLY tool path is dynamic (tool_abi.h +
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
class EditFileTool {
public:
  std::string execute(const Json::Value& args) {
    if (!args.isMember("path") || !args["path"].isString() ||
        !args.isMember("old_string") || !args["old_string"].isString() ||
        !args.isMember("new_string") || !args["new_string"].isString())
      return "Error: `path`, `old_string`, `new_string` required";
    const std::string path = args["path"].asString();
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "Error: cannot open " + path;
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());
    f.close();

    const std::string& oldS = args["old_string"].asString();
    const std::string& newS = args["new_string"].asString();
    if (oldS.empty()) return "Error: `old_string` must not be empty";

    std::size_t pos = 0;
    int hits = 0;
    std::size_t first = std::string::npos;
    while ((pos = content.find(oldS, pos)) != std::string::npos) {
      if (hits == 0) first = pos;
      ++hits;
      pos += oldS.size();
    }
    if (hits == 0)
      return "Error: old_string not found in " + path +
             " (must match exactly, including whitespace)";
    const bool replaceAll =
        args.isMember("replace_all") && args["replace_all"].isBool() &&
        args["replace_all"].asBool();
    if (hits > 1 && !replaceAll)
      return "Error: old_string matched " + std::to_string(hits) +
             " times; provide more surrounding context or set replace_all=true";

    std::string out;
    if (replaceAll) {
      out.reserve(content.size());
      pos = 0;
      std::size_t next;
      while ((next = content.find(oldS, pos)) != std::string::npos) {
        out.append(content, pos, next - pos);
        out.append(newS);
        pos = next + oldS.size();
      }
      out.append(content, pos, std::string::npos);
    } else {
      out = content;
      out.replace(first, oldS.size(), newS);
    }

    std::ofstream w(path, std::ios::binary | std::ios::trunc);
    if (!w.is_open()) return "Error: cannot reopen " + path + " for writing";
    w.write(out.data(), static_cast<std::streamsize>(out.size()));
    if (!w.good()) return "Error: write failed for " + path;

    // Unified-diff payload for the TUI's colored rendering (opencode-style:
    // sign-colored +/- lines, no @@ headers). Bounded to 40 lines total so
    // a replace_all over a huge pattern can't flood the tool result.
    std::string diff;
    {
      std::istringstream oldIs(oldS), newIs(newS);
      std::vector<std::string> oldL, newL;
      std::string ln;
      while (std::getline(oldIs, ln)) oldL.push_back(ln);
      while (std::getline(newIs, ln)) newL.push_back(ln);
      int emitted = 0;
      const int kMaxDiffLines = 40;
      for (size_t i = 0; i < oldL.size() && emitted < kMaxDiffLines; ++i, ++emitted)
        diff += "-" + oldL[i] + "\n";
      for (size_t i = 0; i < newL.size() && emitted < kMaxDiffLines; ++i, ++emitted)
        diff += "+" + newL[i] + "\n";
    }
    return "Edited " + path + " (" + std::to_string(hits) +
           (replaceAll ? " occurrence(s) replaced)\n" : " occurrence replaced)\n") +
           diff;
  }
};

}  // namespace

extern "C" std::string tool_execute(const Json::Value& args) {
  return EditFileTool().execute(args);
}

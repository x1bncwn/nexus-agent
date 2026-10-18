// read_file tool plugin — the ONLY tool path is dynamic (tool_abi.h +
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
class ReadFileTool {
public:
  std::string execute(const Json::Value& args) {
    if (!args.isMember("path") || !args["path"].isString())
      return "Error: `path` required";
    const std::string path = args["path"].asString();
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "Error: cannot open " + path;
    // BINARY DETECTION (content-decided, no name/extension lists): a NUL
    // byte in the leading chunk means not-text — reading on would paint
    // raw page bytes into the transcript (the live corruption class).
    // Report honestly and refuse, like every reader does.
    {
      std::string probe(8192, '\0');
      f.read(probe.data(), (std::streamsize)probe.size());
      probe.resize((size_t)f.gcount());
      if (probe.find('\0') != std::string::npos)
        return "Error: binary file (contains NUL bytes) — read_file is a "
               "text tool; use the shell tool with strings/xdd for binary "
               "inspection";
      f.clear();
      f.seekg(0);
    }
    int offset = 1, maxLines = 1000;
    // Canonical first, then aliases (claudex naming).
    {
      const Json::Value ov = args.get("offset_line", args.get("offset", 1));
      // jsoncpp casts throw on wrong shapes; degrade to defaults instead.
      offset = (ov.isIntegral() || ov.isNumeric()) ? ov.asInt() : 1;
    }
    if (offset < 1) offset = 1;
    {
      const Json::Value mv = args.get("max_lines", args.get("limit", 1000));
      maxLines = (mv.isIntegral() || mv.isNumeric()) ? mv.asInt() : 1000;
    }
    if (maxLines < 1) maxLines = 1000;
    constexpr std::size_t kMaxBytes = 512 * 1024;
    std::string out;
    std::string line;
    int lineno = 0, emitted = 0;
    while (emitted < maxLines && std::getline(f, line)) {
      ++lineno;
      if (lineno < offset) continue;
      out += std::to_string(lineno) + "\t" + line + "\n";
      if (out.size() > kMaxBytes) { out += "...(truncated at 512KB)\n"; break; }
      ++emitted;
    }
    if (emitted == 0 && lineno == 0) return "(empty file)";
    if (emitted == 0) return "(offset beyond end of file)";
    return out;
  }
};

}  // namespace

extern "C" std::string tool_execute(const Json::Value& args) {
  return ReadFileTool().execute(args);
}

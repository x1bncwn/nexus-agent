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

#include "core/json_util.h"
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

using namespace nexus;  // schema helpers + policy types
class ReadFileTool {
public:
  std::string execute(const rapidjson::Value& args) {
    if (!args.IsObject() || !args.HasMember("path") ||
        !args["path"].IsString())
      return "Error: `path` required";
    const std::string path = getString(args, "path");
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
      // Canonical key first, then the alias; a wrong-typed value degrades
      // to the default (getInt never throws).
      const char* key = args.HasMember("offset_line")
                            ? "offset_line"
                            : (args.HasMember("offset") ? "offset" : nullptr);
      offset = key ? getInt(args, key, 1) : 1;
    }
    if (offset < 1) offset = 1;
    {
      const char* key = args.HasMember("max_lines")
                            ? "max_lines"
                            : (args.HasMember("limit") ? "limit" : nullptr);
      maxLines = key ? getInt(args, key, 1000) : 1000;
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

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return ReadFileTool().execute(args);
}

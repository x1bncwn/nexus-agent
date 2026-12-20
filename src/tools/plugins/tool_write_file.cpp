// write_file tool plugin — the ONLY tool path is dynamic (tool_abi.h +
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
class WriteFileTool {
public:
  std::string execute(const rapidjson::Value& args) {
    if (!args.IsObject() || !args.HasMember("path") ||
        !args["path"].IsString() || !args.HasMember("content") ||
        !args["content"].IsString())
      return "Error: `path` and `content` required";
    const std::string path = getString(args, "path");
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return "Error: cannot open " + path + " for writing";
    const std::string content = getString(args, "content");
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!f.good()) return "Error: write failed for " + path;
    return "Wrote " + std::to_string(content.size()) + " bytes to " + path;
  }
};

}  // namespace

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return WriteFileTool().execute(args);
}

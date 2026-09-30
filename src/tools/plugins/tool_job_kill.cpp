// job_kill tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "tools/job_registry.h"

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

std::shared_ptr<nexus::JobRegistry> g_jobs;

using namespace nexus;  // schema helpers + policy types
std::string joinVisibleDelta(const std::vector<nexus::JobChunk>& chunks,
                             bool& anyErr, std::string& errText) {
  std::string out;
  for (const auto& c : chunks) {
    if (c.channel == nexus::JobChannel::Stdout) out += c.text;
    else if (c.channel == nexus::JobChannel::Stderr) { errText += c.text; anyErr = true; }
    // Log channel: producer narration — never reaches the model (dsh).
  }
  return out;
}

std::string jobStatusLine(const nexus::JobView& v) {
  return v.detail.empty()
      ? "[status: " + nexus::jobStatusName(v.status) + "]"
      : "[status: " + nexus::jobStatusName(v.status) + ", " + v.detail + "]";
}

class JobKillTool {
 public:
  std::string execute(const Json::Value& args) {
    if (!args.isMember("job_id") || !args["job_id"].isString())
      return "Error: job_id parameter required";
    if (!g_jobs) return "Error: job registry unavailable";
    std::string err;
    std::string reason = args.isMember("reason") && args["reason"].isString()
                             ? args["reason"].asString() : std::string();
    std::string res = g_jobs->killJob(g_jobs->ownerSession(),
                                      args["job_id"].asString(), reason, err);
    if (res.empty()) return "Error: " + err;
    if (res == "already-finished") {
      nexus::JobRead rd;
      if (g_jobs->readJob(g_jobs->ownerSession(), args["job_id"].asString(),
                         rd, err))
        return "job " + rd.job.id + " had already finished " +
               jobStatusLine(rd.job);
      return "job " + args["job_id"].asString() + " had already finished";
    }
    return "requested cancellation of job " + args["job_id"].asString();
  }
};

}  // namespace

namespace {
}  // namespace

extern "C" void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs) {
  g_jobs = std::move(jobs);
}

extern "C" std::string tool_execute(const Json::Value& args) {
  return JobKillTool().execute(args);
}

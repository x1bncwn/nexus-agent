// job_output tool plugin — the ONLY tool path is dynamic (tool_abi.h +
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

class JobOutputTool {
 public:
  std::string execute(const Json::Value& args) {
    if (!args.isMember("job_id") || !args["job_id"].isString())
      return "Error: job_id parameter required";
    if (!g_jobs) return "Error: job registry unavailable";
    const std::string id = args["job_id"].asString();
    const bool wait = args.isMember("wait") && args["wait"].isBool() &&
                     args["wait"].asBool();
    int timeoutMs = 30000;
    if (args.isMember("timeout_ms") && args["timeout_ms"].isNumeric())
      timeoutMs = std::max(1, std::min(600000,
                     (int)args["timeout_ms"].asLargestInt()));
    nexus::JobRead rd;
    std::string err;
    bool ok = wait ? g_jobs->readJobWait(g_jobs->ownerSession(), id,
                                        timeoutMs, rd, err)
                   : g_jobs->readJob(g_jobs->ownerSession(), id, rd, err);
    if (!ok) return "Error: " + err;
    // renderModelDelta parity: stdout in order, stderr in one marked
    // section, dropped-output notice naming spill files when lossy.
    bool anyErr = false;
    std::string errText;
    std::string body = joinVisibleDelta(rd.chunks, anyErr, errText);
    if (anyErr) {
      if (!body.empty() && body.back() != '\n') body += "\n";
      body += "[stderr]\n" + errText;
    }
    if (rd.lossy) {
      std::string paths;
      for (const auto& sp : rd.job.spillPaths)
        paths += (paths.empty() ? "" : ", ") + sp;
      if (!body.empty() && body.back() != '\n') body += "\n";
      body += "[some output was dropped from memory; full output: " +
              (paths.empty() ? std::string("(unavailable)") : paths) + "]";
    }
    if (rd.hasResult) {
      if (!body.empty() && body.back() != '\n') body += "\n";
      body += rd.result;
    }
    if (body.empty()) body = "(no new output)";
    else if (body.back() != '\n') body += "\n";
    return body + jobStatusLine(rd.job);
  }
};

}  // namespace

namespace {
}  // namespace

extern "C" void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs) {
  g_jobs = std::move(jobs);
}

extern "C" std::string tool_execute(const Json::Value& args) {
  return JobOutputTool().execute(args);
}

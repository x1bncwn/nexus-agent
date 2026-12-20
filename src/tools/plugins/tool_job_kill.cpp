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

#include "core/json_util.h"
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

// The injected job registry — published/consumed through the atomic
// helpers (the plugin-global race; tool_abi.h). The PluginOwner type has
// NO operator->, so a call straight through the injected owner does not
// compile (the trap is a compile error, not a runtime race).
nexus::PluginOwner<nexus::JobRegistry> g_jobs;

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
  std::string execute(const rapidjson::Value& args) {
    if (!args.IsObject() || !args.HasMember("job_id") ||
        !args["job_id"].IsString())
      return "Error: job_id parameter required";
    // THE ACQUIRED COPY (the plugin-ABI race, 2026-12-08): the host
    // re-publishes the registry on the UI thread while this call runs on
    // the worker. A method call straight through the global holds NO
    // reference — the registry could be freed under the call. The
    // acquired copy holds one.
    auto jobs = g_jobs.acquire();
    if (!jobs) return "Error: job registry unavailable";
    std::string err;
    std::string reason = getString(args, "reason");
    std::string res = jobs->killJob(jobs->ownerSession(),
                                    getString(args, "job_id"), reason, err);
    if (res.empty()) return "Error: " + err;
    if (res == "already-finished") {
      nexus::JobRead rd;
      if (jobs->readJob(jobs->ownerSession(), getString(args, "job_id"), rd,
                        err))
        return "job " + rd.job.id + " had already finished " +
               jobStatusLine(rd.job);
      return "job " + getString(args, "job_id") + " had already finished";
    }
    return "requested cancellation of job " + getString(args, "job_id");
  }
};

}  // namespace

namespace {
}  // namespace

extern "C" void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs) {
  g_jobs.publish(std::move(jobs));
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return JobKillTool().execute(args);
}

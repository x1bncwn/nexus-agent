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

#include "core/json_util.h"
#include "core/logger.hpp"
#include "core/tool_output.h"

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

class JobOutputTool {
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
    const std::string id = getString(args, "job_id");
    const bool wait = getBool(args, "wait");
    int timeoutMs = 30000;
    if (args.HasMember("timeout_ms") && args["timeout_ms"].IsNumber())
      timeoutMs = std::max(1, std::min(600000,
                     static_cast<int>(getInt64(args, "timeout_ms"))));
    nexus::JobRead rd;
    std::string err;
    bool ok = wait ? jobs->readJobWait(jobs->ownerSession(), id,
                                        timeoutMs, rd, err)
                   : jobs->readJob(jobs->ownerSession(), id, rd, err);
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
    // REA recovery (Task 3): the executable paging line ✓ — a compact JSON
    // line between the body and the status line when the read was LOSSY
    // and a spill exists ✓ (the in-band notice keeps naming ALL spill
    // paths ✓). Fail-open: lossy with no spill paths → NO line ✓.
    const std::string deliveryLine =
        rd.lossy && !rd.job.spillPaths.empty()
            ? lossyDeliveryLine(rd.job.spillPaths.front()) + "\n"
            : std::string();
    return body + deliveryLine + jobStatusLine(rd.job);
  }
};

}  // namespace

namespace {
}  // namespace

extern "C" void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs) {
  g_jobs.publish(std::move(jobs));
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return JobOutputTool().execute(args);
}

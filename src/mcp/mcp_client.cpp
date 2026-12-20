// Stage-2 inbound MCP client implementation — see mcp_client.h for the
// contract. Bodies are driven by tests/test_mcp_client.cpp (protocol,
// fixtures, timeout/death posture); the manager's connectAll lands with
// its own tests (Task 4).

#include "mcp/mcp_client.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include <algorithm>

#include "config.h"
#include "core/logger.hpp"
#include "tools/tool_manager.h"

namespace mcp {

using namespace nexus;  // JSON primitives (core/json_util.h)

namespace {

constexpr std::size_t kMaxLineBytes = 1 << 20;   // mirrors the Stage-1 cap
constexpr std::size_t kStderrCap = 64 * 1024;    // diagnostic tail cap
constexpr const char* kProtocolVersion = "2025-06-18";

}  // namespace

McpClient::McpClient(std::string serverName, std::vector<std::string> argv,
                     std::map<std::string, std::string> envOverrides,
                     std::string workdir)
    : name_(std::move(serverName)),
      argv_(std::move(argv)),
      envOverrides_(std::move(envOverrides)),
      workdir_(std::move(workdir)) {}

McpClient::~McpClient() { shutdown(); }

int64_t McpClient::nowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool McpClient::alive() {
  // "Child process up" — NOT "handshake done": the initialize exchange
  // itself runs through request(), so this must be true pre-handshake.
  // (connected_ tracks the handshake separately for shutdown paths.)
  if (childPid_ <= 0) return false;
  int st = 0;
  if (waitpid(childPid_, &st, WNOHANG) != 0) {
    if (connected_) {
      /// M6: first dead-server detection gets one WARN — operators should
      /// not have to read the model transcript to notice the death.
      Logger::log("[mcp] server '" + name_ +
                      "' died (reaped); calls will return 'not connected'",
                  Logger::WARN, "mcp");
    }
    connected_ = false;
    return false;
  }
  return true;
}

void McpClient::shutdown() {
  connected_ = false;
  if (stdinFd_ >= 0) {
    ::close(stdinFd_);  // EOF: the well-behaved stdio server's exit signal
    stdinFd_ = -1;
  }
  if (childPid_ > 0) {
    // Staged kill (JobRegistry discipline): EOF grace, TERM, 2s, KILL.
    bool reaped = false;
    for (int i = 0; i < 30 && !reaped; ++i) {  // ~300ms EOF grace
      int st = 0;
      if (waitpid(childPid_, &st, WNOHANG) != 0) reaped = true;
      else ::usleep(10 * 1000);
    }
    if (!reaped) ::kill(childPid_, SIGTERM);
    for (int i = 0; i < 200 && !reaped; ++i) {  // 2s TERM grace
      int st = 0;
      if (waitpid(childPid_, &st, WNOHANG) != 0) reaped = true;
      else ::usleep(10 * 1000);
    }
    if (!reaped) {
      ::kill(childPid_, SIGKILL);
      int st = 0;
      waitpid(childPid_, &st, 0);  // blocking final reap
    }
    childPid_ = -1;
  }
  if (stdoutFd_ >= 0) { ::close(stdoutFd_); stdoutFd_ = -1; }
  if (stderrFd_ >= 0) { ::close(stderrFd_); stderrFd_ = -1; }
  if (!stderrTail_.empty()) {
    std::string tail = stderrTail_;
    if (tail.size() > 2048) tail = tail.substr(tail.size() - 2048);
    Logger::log("[mcp] server '" + name_ + "' stderr tail: " + tail,
                Logger::INFO, "mcp");
    stderrTail_.clear();
  }
}

std::string McpClient::normalizeServerName(const std::string& raw) {
  std::string out;
  for (const char c : raw) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '-';
    out.push_back(ok ? c : '_');
  }
  if (out.size() > 64) out.resize(64);
  return out;
}

// --- internals --------------------------------------------------------------

namespace {

// Drain the child's stderr when poll reports it readable (capped tail).
// The fd is NONBLOCKING (set after fork, JobRegistry capture parity): a
// sustained firehose (npm/npx servers are loud) must surface as EAGAIN
// here, never as an infinite loop of full blocking reads — the request
// deadline lives in readLine's caller, and a blocking fd would defeat it
// (review I2: the worker wedged with no Esc path).
void drainStderr(int fd, std::string& tail) {
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n <= 0) break;  // EAGAIN (drained) / EOF / error: done this wake
    if (tail.size() < kStderrCap) {
      const std::size_t room = kStderrCap - tail.size();
      tail.append(buf, static_cast<std::size_t>(n) < room
                           ? static_cast<std::size_t>(n)
                           : room);
    }
  }
}

}  // namespace

// SIGPIPE posture (subprocess-owning-library standard): the host process
// IGNORES SIGPIPE process-wide; dead pipes surface as EPIPE from write().
// Per-write masking cannot work: the write queues a pending SIGPIPE that
// fires the instant the mask lifts (observed: ~SigpipeBlock killed the
// host). Idempotent; safe next to curl (SIGPIPE-agnostic) and plugins.
void ignoreSigpipeOnce() {
  static bool done = false;
  if (!done) {
    ::signal(SIGPIPE, SIG_IGN);
    done = true;
  }
}

bool McpClient::writeLine(const std::string& line) {
  if (stdinFd_ < 0) return false;
  std::size_t off = 0;
  while (off < line.size()) {
    const ssize_t n = ::write(stdinFd_, line.data() + off, line.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      connected_ = false;
      return false;
    }
    off += static_cast<std::size_t>(n);
  }
  const ssize_t n = ::write(stdinFd_, "\n", 1);
  if (n < 0 && errno != EINTR) {
    connected_ = false;
    return false;  // the trailing newline write failing IS a failed write
  }
  return true;
}

// Reads one '\n'-terminated line. False on EOF/dead child; timedOut set
// when the budget expired; oversized set when the line exceeded the cap
// (the rest of the line is drained so the next message stays in frame).
bool McpClient::readLine(int timeoutMs, bool* timedOut, bool* oversized,
                         std::string* out) {
  out->clear();
  *timedOut = false;
  *oversized = false;
  const int64_t deadlineMs = nowMs() + timeoutMs;
  for (;;) {
    while (!lineBuf_.empty()) {
      const std::size_t nl = lineBuf_.find('\n');
      if (nl == std::string::npos) break;  // need more bytes
      std::string line = lineBuf_.substr(0, nl);
      lineBuf_.erase(0, nl + 1);
      if (overBudget_) {
        // The WHOLE line was over-cap (every prior cap-full was marked
        // and discarded); the newline closes it. Report, stay in frame.
        overBudget_ = false;
        *oversized = true;
        *out = std::move(line);
        return true;
      }
      if (!line.empty() && line.back() == '\r') line.pop_back();
      *out = std::move(line);
      return true;
    }
    if (lineBuf_.size() >= kMaxLineBytes) {
      overBudget_ = true;  // cap hit without a newline: discard, keep flag
      lineBuf_.clear();
    }
    const int64_t remain = deadlineMs - nowMs();
    if (remain <= 0) { *timedOut = true; return false; }
    struct pollfd fds[2];
    fds[0].fd = stdoutFd_;
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    fds[1].fd = stderrFd_ >= 0 ? stderrFd_ : -1;
    fds[1].events = POLLIN;
    fds[1].revents = 0;
    const int r = ::poll(fds, 2, static_cast<int>(remain));
    if (r < 0) {
      if (errno == EINTR) continue;
      connected_ = false;
      return false;
    }
    if (r == 0) continue;  // loop top re-checks the deadline
    if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
      /// M1: level-triggered POLLHUP on a closed stderr would spin the
      /// poll loop hot until the deadline — drain once and retire the fd.
      drainStderr(stderrFd_, stderrTail_);
      if (fds[1].revents & (POLLHUP | POLLERR)) {
        ::close(stderrFd_);
        stderrFd_ = -1;
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP)) {
      char buf[8192];
      const ssize_t n = ::read(stdoutFd_, buf, sizeof(buf));
      if (n > 0) {
        if (lineBuf_.size() < kMaxLineBytes) {
          const std::size_t room = kMaxLineBytes - lineBuf_.size();
          lineBuf_.append(buf, static_cast<std::size_t>(n) < room
                                   ? static_cast<std::size_t>(n)
                                   : room);
        }
        if (lineBuf_.size() >= kMaxLineBytes) overBudget_ = true;
      } else if (n == 0) {
        connected_ = false;  // server closed its stdout: it is dead
        return false;
      } else if (errno != EINTR && errno != EAGAIN) {
        connected_ = false;
        return false;
      }
    }
  }
}

// One serial request/response exchange. ok=false fills `error` with an
// "Error: ..." string (timeout / death / oversized / JSON-RPC error).
bool McpClient::request(const std::string& method,
                        const rapidjson::Value& params, int timeoutMs,
                        rapidjson::Document* result, std::string* error) {
  if (childPid_ <= 0 || stdinFd_ < 0 || stdoutFd_ < 0) {
    *error = "Error: MCP server '" + name_ + "' is not connected";
    return false;
  }
  const int sentId = nextRequestId_++;
  rapidjson::Document req;
  req.SetObject();
  auto& alloc = req.GetAllocator();
  req.AddMember("jsonrpc", makeString("2.0", alloc), alloc);
  req.AddMember("id", makeInt(sentId), alloc);
  req.AddMember("method", makeString(method, alloc), alloc);
  {
    // The params tree may come from another document; deep-copy so the
    // request owns everything it serializes.
    rapidjson::Value p;
    p.CopyFrom(params, alloc);
    req.AddMember("params", p, alloc);
  }
  if (!writeLine(serializeJson(req))) {
    *error = "Error: MCP server '" + name_ + "' pipe closed on write";
    return false;
  }
  const int64_t deadlineMs = nowMs() + timeoutMs;
  for (;;) {
    const int64_t remain = deadlineMs - nowMs();
    if (remain <= 0) {
      *error = "Error: MCP call to '" + name_ + "' timed out after " +
               std::to_string(timeoutMs) + "ms (server left running)";
      return false;
    }
    bool timedOut = false, oversized = false;
    std::string line;
    if (!readLine(static_cast<int>(remain), &timedOut, &oversized, &line)) {
      if (timedOut) {
        *error = "Error: MCP call to '" + name_ + "' timed out after " +
                 std::to_string(timeoutMs) + "ms (server left running)";
      } else {
        *error = "Error: MCP server '" + name_ + "' is not connected";
      }
      return false;
    }
    if (oversized) {
      *error = "Error: MCP response line exceeds 1 MiB (connection kept)";
      return false;
    }
    rapidjson::Document msg;
    if (!parseJson(line, msg) || !msg.IsObject()) {
      Logger::log("[mcp] '" + name_ + "': skipping unparseable line",
                  Logger::WARN, "mcp");
      continue;
    }
    if (!msg.HasMember("id")) {
      // Unsolicited/notification line: skipped, connection stays.
      Logger::log("[mcp] '" + name_ + "': skipped notification '" +
                      getString(msg, "method", "?") + "'",
                  Logger::INFO, "mcp");
      continue;
    }
    /// M3: OUR ids are integers — any other id shape (string ids are
    /// legal JSON-RPC) is a foreign line: skip it, keep waiting.
    if (!msg["id"].IsInt() || msg["id"].GetInt() != sentId) {
      Logger::log("[mcp] '" + name_ + "': skipped non-matching id " +
                      serializeJson(msg["id"]) + " (want " +
                      std::to_string(sentId) + ")",
                  Logger::WARN, "mcp");
      continue;
    }
    if (msg.HasMember("error")) {
      // code may be an int or a string per JSON-RPC; render either.
      std::string code = "0";
      if (msg["error"].IsObject() && msg["error"].HasMember("code")) {
        const rapidjson::Value& cv = msg["error"]["code"];
        code = cv.IsString()
                   ? std::string(cv.GetString(), cv.GetStringLength())
                   : serializeJson(cv);
      }
      *error = "Error: MCP server '" + name_ + "': " +
               getString(msg["error"], "message") + " (code " + code + ")";
      return false;
    }
    if (result) {
      result->CopyFrom(msg["result"], result->GetAllocator());
    }
    return true;
  }
}

bool McpClient::connect(int connectTimeoutMs) {
  ignoreSigpipeOnce();
  if (connected_) return true;
  if (argv_.empty() || argv_[0].empty()) return false;

  int inPipe[2] = {-1, -1}, outPipe[2] = {-1, -1}, errPipe[2] = {-1, -1};
  /// M7: a partial pipe() failure must not leak the earlier pipes' fds.
  if (::pipe(inPipe) != 0 || ::pipe(outPipe) != 0 || ::pipe(errPipe) != 0) {
    for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1],
                   errPipe[0], errPipe[1]})
      if (fd >= 0) ::close(fd);
    return false;
  }

  // M9: EVERYTHING the child needs is built HERE, pre-fork — the stretch
  // between fork() and execvp() performs no allocation (async-signal-
  // safety; a forked child of a threaded process deadlocks on an
  // inherited arena lock, and the old scrub loop built std::strings
  // child-side). Env = parent minus NEXUS_* plus configured overrides,
  // snapshotted into "K=V" strings now.
  std::vector<std::vector<char>> argvStorage;
  std::vector<char*> argvPtrs;
  argvStorage.reserve(argv_.size());
  argvPtrs.reserve(argv_.size() + 1);
  for (const auto& a : argv_) {
    argvStorage.emplace_back(a.begin(), a.end());
    argvStorage.back().push_back('\0');
    argvPtrs.push_back(argvStorage.back().data());
  }
  argvPtrs.push_back(nullptr);

  std::vector<std::string> envStrings;
  for (std::size_t k = 0; environ[k]; ++k) {
    if (strncmp(environ[k], "NEXUS_", 6) == 0) continue;  // scrub
    envStrings.emplace_back(environ[k]);
  }
  for (const auto& kv : envOverrides_)
    envStrings.push_back(kv.first + "=" + kv.second);
  std::vector<std::vector<char>> envStorage;
  std::vector<char*> envPtrs;
  envStorage.reserve(envStrings.size());
  envPtrs.reserve(envStrings.size() + 1);
  for (const auto& e : envStrings) {
    envStorage.emplace_back(e.begin(), e.end());
    envStorage.back().push_back('\0');
    envPtrs.push_back(envStorage.back().data());
  }
  envPtrs.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1],
                   errPipe[0], errPipe[1]})
      ::close(fd);
    return false;
  }
  if (pid == 0) {
    // Child: dup2/close/chdir/environ-swap/execvp only — no malloc.
    ::dup2(inPipe[0], STDIN_FILENO);
    ::dup2(outPipe[1], STDOUT_FILENO);
    ::dup2(errPipe[1], STDERR_FILENO);
    for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1],
                   errPipe[0], errPipe[1]})
      ::close(fd);
    if (!workdir_.empty() && ::chdir(workdir_.c_str()) != 0) ::_exit(127);
    environ = envPtrs.data();  // direct swap (putenv-style; no alloc)
    ::execvp(argvPtrs[0], argvPtrs.data());
    ::_exit(127);
  }
  ::close(inPipe[0]);
  ::close(outPipe[1]);
  ::close(errPipe[1]);
  stdinFd_ = inPipe[1];
  stdoutFd_ = outPipe[0];
  stderrFd_ = errPipe[0];
  /// M8: CLOEXEC on the parent-side trio so later forks (shell tool,
  /// background jobs) cannot inherit a server's pipe ends — EOF
  /// discipline stays intact while any child lives.
  for (int fd : {stdinFd_, stdoutFd_, stderrFd_}) {
    const int f = ::fcntl(fd, F_GETFD);
    ::fcntl(fd, F_SETFD, f | FD_CLOEXEC);
  }
  // Nonblocking stderr: drainStderr's EAGAIN break IS the deadline
  // backstop (see drainStderr's comment).
  const int fl = ::fcntl(stderrFd_, F_GETFL, 0);
  ::fcntl(stderrFd_, F_SETFL, fl | O_NONBLOCK);
  childPid_ = pid;

  // Handshake.
  rapidjson::Document params;
  params.SetObject();
  {
    auto& alloc = params.GetAllocator();
    params.AddMember("protocolVersion", makeString(kProtocolVersion, alloc),
                     alloc);
    params.AddMember("capabilities", rapidjson::Value(rapidjson::kObjectType),
                     alloc);
    rapidjson::Value info(rapidjson::kObjectType);
    info.AddMember("name", makeString("nexus-agent", alloc), alloc);
    info.AddMember("version", makeString("dev", alloc), alloc);
    params.AddMember("clientInfo", info, alloc);
  }
  rapidjson::Document result;
  std::string error;
  if (!request("initialize", params, connectTimeoutMs, &result, &error)) {
    Logger::log("[mcp] '" + name_ + "' connect failed: " + error,
                Logger::WARN, "mcp");
    shutdown();
    return false;
  }
  rapidjson::Document initialized;
  initialized.SetObject();
  {
    auto& alloc = initialized.GetAllocator();
    initialized.AddMember("jsonrpc", makeString("2.0", alloc), alloc);
    initialized.AddMember("method",
                          makeString("notifications/initialized", alloc),
                          alloc);
  }
  /// M2: a server dying between its initialize response and this write
  /// must surface as connect()==false (EPIPE), not a phantom "connected".
  if (!writeLine(serializeJson(initialized))) {
    Logger::log("[mcp] '" + name_ + "' died before initialized "
                "(pipe closed)",
                Logger::WARN, "mcp");
    shutdown();
    return false;
  }
  connected_ = true;
  return true;
}

std::vector<McpClient::ToolDef> McpClient::listTools(int timeoutMs) {
  std::vector<ToolDef> out;
  rapidjson::Document params;
  params.SetObject();
  rapidjson::Document result;
  std::string error;
  if (!request("tools/list", params, timeoutMs, &result, &error)) return out;
  if (!result.IsObject() || !result.HasMember("tools") ||
      !result["tools"].IsArray())
    return out;
  for (const auto& t : result["tools"].GetArray()) {
    if (!t.IsObject()) continue;
    ToolDef d;
    d.name = getString(t, "name");
    d.description = getString(t, "description");
    if (t.HasMember("inputSchema")) {
      d.inputSchema.CopyFrom(t["inputSchema"], d.inputSchema.GetAllocator());
    }
    if (!d.name.empty()) out.push_back(std::move(d));
  }
  return out;
}

std::string McpClient::callTool(const std::string& name,
                                const rapidjson::Value& args, int timeoutMs) {
  if (!alive())
    return "Error: MCP server '" + name_ + "' is not connected";
  rapidjson::Document params;
  params.SetObject();
  {
    auto& alloc = params.GetAllocator();
    params.AddMember("name", makeString(name, alloc), alloc);
    rapidjson::Value arguments;
    if (args.IsObject()) {
      arguments.CopyFrom(args, alloc);
    } else {
      arguments.SetObject();
    }
    params.AddMember("arguments", arguments, alloc);
  }
  rapidjson::Document result;
  std::string error;
  if (!request("tools/call", params, timeoutMs, &result, &error))
    return error;
  /// M4: the FIRST TEXT block wins (content[0] may be an image or other
  /// non-text block; the spec says first text).
  std::string text;
  if (result.IsObject() && result.HasMember("content") &&
      result["content"].IsArray()) {
    for (const auto& block : result["content"].GetArray()) {
      if (getString(block, "type") == "text") {
        text = getString(block, "text");
        break;
      }
    }
  }
  if (getBool(result, "isError")) {
    if (text.rfind("Error:", 0) == 0) return text;
    return "Error: " + (text.empty() ? std::string("MCP tool failed")
                                     : text);
  }
  if (text.empty())
    return "Error: MCP server '" + name_ + "' returned no content";
  return text;
}

std::vector<ConnResult> McpClientManager::connectAll(
    const std::map<std::string, agent::McpServerConfig>& servers,
    nexus::ToolManager* tm, int connectTimeoutMs, int defaultCallTimeoutMs) {
  std::vector<ConnResult> rows;
  for (const auto& kv : servers) {
    const std::string& rawName = kv.first;
    const agent::McpServerConfig& sc = kv.second;
    ConnResult row;
    row.server = rawName;  // operator-facing: RAW name
    if (!sc.enabled) {
      row.reason = "disabled";
      rows.push_back(std::move(row));
      continue;
    }
    if (sc.command.empty()) {
      row.reason = "no command configured";
      rows.push_back(std::move(row));
      continue;
    }
    // ${VAR} expansion happens here (config values, spawn time).
    std::map<std::string, std::string> env;
    for (const auto& e : sc.env)
      env[e.first] = agent::expandEnvRefs(e.second);
    std::vector<std::string> argv{sc.command};
    argv.insert(argv.end(), sc.args.begin(), sc.args.end());
    auto client = std::make_unique<McpClient>(rawName, argv, env);
    if (!client->connect(connectTimeoutMs)) {
      row.reason = "connect failed (see log)";
      rows.push_back(std::move(row));
      continue;  // the client reaped itself in connect's failure path
    }
    const std::string prefix =
        "mcp__" + McpClient::normalizeServerName(rawName) + "__";
    auto tools = client->listTools(connectTimeoutMs);
    McpClient* raw = client.get();
    int registered = 0, skipped = 0;
    for (auto& t : tools) {
      if (!sc.allow.empty() &&
          std::find(sc.allow.begin(), sc.allow.end(), t.name) ==
              sc.allow.end()) {
        ++skipped;
        continue;  // allowlist: match on the RAW tool name
      }
      const std::string toolName = prefix + t.name;
      const std::string desc =
          "MCP server '" + rawName + "': " + t.description;
      const int callMs = sc.timeoutMs > 0 ? sc.timeoutMs
                                          : defaultCallTimeoutMs;
      if (!tm || !tm->registerVirtualTool(
                     toolName, desc, t.inputSchema,
                     [raw, toolName, callMs,
                      name = t.name](const rapidjson::Value& args) {
                       (void)toolName;
                       return raw->callTool(name, args, callMs);
                     })) {
        ++skipped;  // duplicate/collision: first registration wins
        Logger::log("[mcp] '" + rawName + "': registration rejected for '" +
                        toolName + "'",
                    Logger::WARN, "mcp");
        continue;
      }
      ++registered;
    }
    row.ok = true;
    row.toolCount = registered;
    if (skipped > 0)
      row.reason = std::to_string(skipped) + " tool(s) skipped";
    clients_.push_back(std::move(client));
    rows.push_back(std::move(row));
  }
  return rows;
}

void McpClientManager::shutdownAll() {
  // NOTE: clients are NOT destroyed here. The registered virtuals'
  // dispatchers capture raw client pointers, and the header contract
  // promises "a dispatcher call after shutdownAll() returns 'Error: ...
  // not connected', never UB — client state stays valid until MANAGER
  // destruction". Shutting down closes pipes + reaps children (the
  // resource-freeing half); the objects stay alive so that contract
  // holds. ~McpClientManager frees them.
  for (auto& c : clients_) c->shutdown();
}

}  // namespace mcp

// shell tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "tools/job_registry.h"
#include "tools/child_exit_fd.h"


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
#ifdef __linux__
#include <sys/syscall.h>
#endif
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
constexpr int kShellTimeoutSeconds = 60;
constexpr int kShellTermGraceSeconds = 2;
// Wait-loop pacing: the poll slice bounds how long the loop may sleep
// before it re-checks the timeout / TERM->KILL deadlines. A child exit is
// normally reported EVENT-DRIVEN (pidfd), so the slice only paces the
// deadline checks.
constexpr int kShellPollSliceMs = 1000;
// Fallback slice for kernels without pidfd_open: with no notification fd
// at all, the loop must poll waitpid() often enough to notice an exit
// promptly. NEVER a sleep to the deadline.
constexpr int kShellExitPollSliceMs = 25;
constexpr std::size_t kShellStdoutCap = 256 * 1024;  // in-memory tail cap
constexpr std::size_t kShellStderrCap = 64 * 1024;
constexpr std::size_t kReadChunk = 16384;

struct Stage { std::vector<std::string> argv; };

// Production timeout is the kShellTimeoutSeconds constant (timeout is
// deployment policy, NOT a model argument — dsh parity). The NEXUS_TEST_
// prefix is the test-only override; the child env scrub means children
// never even see it.
int shellTimeoutSeconds() {
  const char* t = std::getenv("NEXUS_TEST_SHELL_TIMEOUT_S");
  if (t && *t) {
    int v = std::atoi(t);
    if (v > 0) return v;
  }
  return kShellTimeoutSeconds;
}

struct RunResult {
  std::string out, err;             // tail text; "[output truncated...]" notice appended by ShellTool
  bool outTruncated = false, errTruncated = false;
  std::string outSpill, errSpill;   // spill paths, empty when under cap
  int exit_code = -1;
  // Per-stage exit codes, keyed by index, so the caller can see WHICH stage
  // of a pipeline failed (the "how does the pipeline give feedback" gap).
  std::vector<int> stageExitCodes;
  bool timed_out = false;
  long timed_out_ms = 0;
  std::string signalName;           // e.g. "TERM"; empty when none
  // THE DETACHED-HOLDER FLAG (the 2026-12-15 audit, P1): true when every
  // direct stage was reaped but a capture pipe never reached EOF — a
  // process that left the group (setsid/daemonize) is still holding the
  // pipe. The stages' exits are real, but the run is NOT clean: the
  // envelope surfaces this (the `detached` field + the in-band marker) so
  // the model never mistakes an escaped process for a finished run.
  bool detached = false;
  std::string error;
};

namespace {

// Signal number -> harness-style short name ("TERM", "KILL", ...).
std::string shellSignalName(int sig) {
  switch (sig) {
    case SIGHUP: return "HUP";    case SIGINT: return "INT";
    case SIGQUIT: return "QUIT";  case SIGILL: return "ILL";
    case SIGABRT: return "ABRT";  case SIGFPE: return "FPE";
    case SIGKILL: return "KILL";  case SIGSEGV: return "SEGV";
    case SIGPIPE: return "PIPE";  case SIGALRM: return "ALRM";
    case SIGTERM: return "TERM";  case SIGUSR1: return "USR1";
    case SIGUSR2: return "USR2";  case SIGBUS: return "BUS";
    default: return "SIG" + std::to_string(sig);
  }
}

// Child-exit notification fd (Linux >= 5.3): a pidfd becomes readable the
// moment the process exits, so the wait loop is EVENT-DRIVEN — it never has
// to sleep to the timeout deadline to notice that a child is already gone.
// Returns -1 when the kernel has no pidfd_open (or the pid is already
// reaped); the caller then falls back to a bounded poll slice.
//
// Thread-safety: pure syscall wrapper, no shared state.

// Tail-keeping stream capture with a complete-stream spill file. The spill
// opens at the FIRST byte (so it holds the whole stream) and is unlinked at
// completion when the run stayed under cap; a truncated run keeps the file
// and the model gets its path (subprocess.md CollectedOutput parity).
struct StreamCapture {
  std::size_t cap;
  std::string tail;
  bool truncated = false;
  std::size_t total = 0;
  int spillFd = -1;
  std::string spillPath;

  explicit StreamCapture(std::size_t c) : cap(c) {}

  void feed(const char* data, std::size_t n) {
    total += n;
    if (spillFd < 0 && n > 0) {
      const char* dir = std::getenv("TMPDIR");
      std::string tmpl = std::string(dir && *dir ? dir : "/tmp") +
                         "/nexus-agent-shell-XXXXXX";
      std::vector<char> buf(tmpl.begin(), tmpl.end());
      buf.push_back('\0');
      spillFd = mkstemp(buf.data());
      if (spillFd >= 0) spillPath = buf.data();
    }
    if (spillFd >= 0) {
      ssize_t w = write(spillFd, data, n);
      (void)w;  // best-effort: a failed spill downgrades to tail-only
    }
    if (tail.size() + n > cap) truncated = true;
    tail.append(data, n);
    // Amortized tail window: drop the excess in >=32KiB chunks.
    if (tail.size() > cap + 32 * 1024)
      tail.erase(0, tail.size() - cap);
  }

  // Final text: tail, trimmed to the cap window.
  std::string text() const {
    if (tail.size() > cap) return tail.substr(tail.size() - cap);
    return tail;
  }

  void finish() {
    if (spillFd >= 0) {
      close(spillFd);
      spillFd = -1;
      if (!truncated) {
        unlink(spillPath.c_str());
        spillPath.clear();
      }
    }
  }
};

}  // namespace

RunResult runPipeline(const std::vector<Stage>& stages) {
  RunResult r;
  const std::size_t n = stages.size();
  if (n == 0) { r.error = "empty pipeline"; return r; }
  r.stageExitCodes.assign(n, -1);

  std::vector<std::array<int, 2>> inter(n > 0 ? n - 1 : 0);
  std::array<int, 2> cap{-1, -1}, errcap{-1, -1};
  auto closeAll = [&]() {
    for (auto& p : inter) { if (p[0] >= 0) close(p[0]); if (p[1] >= 0) close(p[1]); }
    if (cap[0] >= 0) close(cap[0]);
    if (cap[1] >= 0) close(cap[1]);
    if (errcap[0] >= 0) close(errcap[0]);
    if (errcap[1] >= 0) close(errcap[1]);
  };
  for (auto& p : inter)
    if (pipe(p.data()) != 0) { r.error = "pipe() failed"; return r; }
  if (pipe(cap.data()) != 0) { closeAll(); r.error = "capture pipe failed"; return r; }
  if (pipe(errcap.data()) != 0) { closeAll(); r.error = "stderr capture pipe failed"; return r; }

  std::vector<pid_t> children;
  children.reserve(n);
  // THE STDIN CONTRACT (2026-11-15 — the operator's live report): stage
  // ZERO gets an EMPTY stdin (/dev/null). A command that reads stdin must
  // see EOF at once: `sed -n '40,300p'` with no filename reads stdin, and
  // without this it inherited the agent's still-open TUI stdin — it waited
  // for 60 s and was killed (the live tool row: exit -15, "timed out after
  // 60000ms", "killed by signal: TERM"). Later stages keep the previous
  // stage's pipe (the pipeline semantics are unchanged).
  const int devNullFd = open("/dev/null", O_RDONLY);
  for (std::size_t i = 0; i < n; ++i) {
    pid_t pid = fork();
    if (pid < 0) {
      r.error = "fork() failed";
      closeAll();
      if (devNullFd >= 0) close(devNullFd);
      for (pid_t ch : children) { kill(ch, SIGKILL); waitpid(ch, nullptr, 0); }
      return r;
    }
    if (pid == 0) {
      setpgid(0, 0);
      if (i > 0) dup2(inter[i - 1][0], STDIN_FILENO);
      else if (devNullFd >= 0) dup2(devNullFd, STDIN_FILENO);
      if (devNullFd >= 0) close(devNullFd);
      if (i + 1 < n) dup2(inter[i][1], STDOUT_FILENO);
      else dup2(cap[1], STDOUT_FILENO);
      dup2(errcap[1], STDERR_FILENO);
      for (auto& p : inter) { close(p[0]); close(p[1]); }
      close(cap[0]); close(cap[1]); close(errcap[0]); close(errcap[1]);
      // NEXUS_* scrub (dsh DSH_* ambient-discard parity): agent-owned
      // process facts never leak into child environments, so a stale
      // fact can't be inherited and acted on. Child-side mutation only
      // (copy-on-write; the parent env is untouched).
      {
        for (std::size_t k = 0; environ[k]; ) {
          if (strncmp(environ[k], "NEXUS_", 6) == 0) {
            const char* eq = strchr(environ[k], '=');
            std::string name(environ[k],
                             eq ? (std::size_t)(eq - environ[k])
                                : strlen(environ[k]));
            unsetenv(name.c_str());
            k = 0;  // unsetenv compacts the array; rescan from the top
          } else {
            ++k;
          }
        }
      }
      std::vector<std::vector<char>> storage;
      std::vector<char*> ptrs;
      storage.reserve(stages[i].argv.size());
      ptrs.reserve(stages[i].argv.size() + 1);
      for (const auto& sa : stages[i].argv) {
        storage.emplace_back(sa.begin(), sa.end());
        storage.back().push_back('\0');
        ptrs.push_back(storage.back().data());
      }
      ptrs.push_back(nullptr);
      execvp(stages[i].argv.front().c_str(), ptrs.data());
      std::string e = "execvp failed: " + std::string(strerror(errno));
      ssize_t w = write(STDERR_FILENO, e.data(), e.size());
      (void)w;
      _exit(127);
    }
    children.push_back(pid);
  }
  if (devNullFd >= 0) close(devNullFd);  // the parent's copy (the children have their own)

  for (auto& p : inter) { close(p[0]); close(p[1]); }
  close(cap[1]); close(errcap[1]);
  int cf = fcntl(cap[0], F_GETFL, 0);   if (cf >= 0) fcntl(cap[0], F_SETFL, cf | O_NONBLOCK);
  int ef = fcntl(errcap[0], F_GETFL, 0); if (ef >= 0) fcntl(errcap[0], F_SETFL, ef | O_NONBLOCK);

  StreamCapture outCap(kShellStdoutCap), errCap(kShellStderrCap);
  auto drainFd = [](int fd, StreamCapture& c) -> bool {
    std::array<char, kReadChunk> buf;
    for (;;) {
      ssize_t nrd = read(fd, buf.data(), buf.size());
      if (nrd > 0) { c.feed(buf.data(), (std::size_t)nrd); continue; }
      if (nrd == 0) return true;
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return false;
      return true;
    }
  };

  const int timeout_s = shellTimeoutSeconds();
  const long timeout_ms = (long)timeout_s * 1000;
  auto start = std::chrono::steady_clock::now();
  bool timed_out = false, killed_hard = false, all_reaped = false;
  auto term_at = start;  // armed when the TERM wave fires
  int last_status = 0, last_signal = 0;

  // CHILD-EXIT NOTIFICATION (2026-11-15). The wait loop used to treat
  // "both capture pipes hit EOF" as "nothing left to watch" and then sleep
  // until the TIMEOUT DEADLINE. A child whose stdout/stderr close before
  // it becomes reapable (the fds close in exit_files(), the zombie appears
  // a moment later) therefore parked the parent for the whole timeout: the
  // operator's live `cat`/`sed` calls intermittently hung for the full 60 s
  // even though the child had already exited.
  //
  // A pidfd (Linux >= 5.3) reports the exit as an EVENT: poll() returns the
  // instant the child is gone and the reap follows immediately. The
  // deadline waits become a backstop, never the primary path. Kernels
  // without pidfd_open fall back to a bounded poll slice.
  std::vector<int> pidfds(children.size(), -1);
  for (std::size_t i = 0; i < children.size(); ++i) {
    if (children[i] <= 0) continue;
    int pfd = nexus::openChildExitFd(children[i]);
    if (pfd >= 0) pidfds[i] = pfd;
  }

  while (!all_reaped) {
    std::vector<struct pollfd> pfds;
    if (cap[0] >= 0) pfds.push_back({cap[0], POLLIN, 0});
    if (errcap[0] >= 0) pfds.push_back({errcap[0], POLLIN, 0});
    for (int pfd : pidfds) if (pfd >= 0) pfds.push_back({pfd, POLLIN, 0});

    // Wait for output, a child exit, or the next deadline check. The slice
    // paces the deadline checks; the pidfd makes the exit prompt.
    auto now = std::chrono::steady_clock::now();
    auto next_deadline =
        timed_out ? term_at + std::chrono::seconds(kShellTermGraceSeconds)
                  : start + std::chrono::milliseconds(timeout_ms);
    long long remain_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(next_deadline - now)
            .count();
    int wait_ms = kShellPollSliceMs;
    if (remain_ms >= 0 && remain_ms < wait_ms) wait_ms = (int)remain_ms;
    if (pfds.empty()) {
      // No notification fd at all (old kernel, no pidfd): poll waitpid()
      // on a bounded slice so an exit is noticed promptly. NEVER sleep to
      // the deadline.
      wait_ms = kShellExitPollSliceMs;
    }
    if (wait_ms < 1) wait_ms = 1;

    int pret = poll(pfds.data(), pfds.size(), wait_ms);
    if (pret > 0) {
      for (const auto& pfd : pfds) {
        if (pfd.revents == 0) continue;
        if (pfd.fd == cap[0] && cap[0] >= 0 && drainFd(cap[0], outCap)) { close(cap[0]); cap[0] = -1; }
        else if (pfd.fd == errcap[0] && errcap[0] >= 0 && drainFd(errcap[0], errCap)) { close(errcap[0]); errcap[0] = -1; }
      }
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
      if (children[i] <= 0) continue;
      int status;
      pid_t wr = waitpid(children[i], &status, WNOHANG);
      if (wr == children[i]) {
        if (WIFEXITED(status)) r.stageExitCodes[i] = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) r.stageExitCodes[i] = -WTERMSIG(status);
        if (i == children.size() - 1) {
          if (WIFEXITED(status)) { last_status = WEXITSTATUS(status); last_signal = 0; }
          else if (WIFSIGNALED(status)) { last_status = -WTERMSIG(status); last_signal = WTERMSIG(status); }
        }
        children[i] = -1;
        if (i < pidfds.size() && pidfds[i] >= 0) { close(pidfds[i]); pidfds[i] = -1; }
      } else if (wr < 0 && errno == ECHILD) {
        children[i] = -1;
        if (i < pidfds.size() && pidfds[i] >= 0) { close(pidfds[i]); pidfds[i] = -1; }
      }
    }
    all_reaped = true;
    for (pid_t cch : children) if (cch > 0) { all_reaped = false; break; }
    if (all_reaped) break;
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start);
    if (!timed_out && elapsed.count() >= timeout_ms) {
      timed_out = true;
      term_at = std::chrono::steady_clock::now();
      // Staged kill, wave 1: TERM the process GROUP (each child did
      // setpgid(0,0), so pgid == child's own pid) — a trapping child gets
      // its grace window to unwind — AND the direct child itself
      // (job_registry killAll parity, :659): a child that re-grouped
      // itself (setpgid to another pgid, same session) is outside the
      // group we signal but still ours to stop. The group wave covers the
      // trapping child's grandchildren; the direct wave covers the
      // re-grouped child.
      for (pid_t cch : children) {
        if (cch > 0) {
          kill(-cch, SIGTERM);
          kill(cch, SIGTERM);
        }
      }
    }
    if (timed_out && !killed_hard &&
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - term_at).count() >=
            kShellTermGraceSeconds) {
      killed_hard = true;
      // Wave 2: grace expired; KILL the group AND the direct child (same
      // two-target rule as wave 1).
      for (pid_t cch : children) {
        if (cch > 0) {
          kill(-cch, SIGKILL);
          kill(cch, SIGKILL);
        }
      }
    }
    // fd-driven: poll() above owns the wait; no progress-fallback sleep.
  }
  // THE DETACHED-HOLDER DETECTION (the 2026-12-15 audit, P1): the loop
  // exited because every DIRECT stage was reaped — so every stage's copy
  // of the capture write-ends is closed. Drain each pipe ONE final pass:
  //   - EOF (read returns 0)  → all writers are gone → clean pipeline end;
  //   - EAGAIN (nothing buffered, fd still open) → a NON-stage writer
  //     holds the write end — a process that left the group
  //     (setsid/daemonize) inherited the fd and escaped every kill wave.
  // EAGAIN here is not a timing race: once all stages are reaped, "a write
  // end is open" has exactly one meaning. Flag the run — the stages' exits
  // are real, but the envelope must report the escapee (`detached` field +
  // in-band marker), never present it as a clean run. (A plain `fd >= 0`
  // check here would misfire on EVERY run — the read end is always
  // technically open until we close it; EOF-vs-EAGAIN is the signal.)
  {
    const bool outEof = cap[0] < 0 || drainFd(cap[0], outCap);
    const bool errEof = errcap[0] < 0 || drainFd(errcap[0], errCap);
    // NO !timed_out guard: a timed-out run whose kill waves missed a
    // session-leaver is EQUALLY an escapee — the envelope then reports
    // timed_out:true AND detached:true (both honest first-cause fields).
    if (!outEof || !errEof) r.detached = true;
  }
  for (int pfd : pidfds) if (pfd >= 0) close(pfd);
  if (cap[0] >= 0) drainFd(cap[0], outCap);
  if (errcap[0] >= 0) drainFd(errcap[0], errCap);
  if (cap[0] >= 0) close(cap[0]);
  if (errcap[0] >= 0) close(errcap[0]);
  outCap.finish();
  errCap.finish();

  r.out = outCap.text();
  r.err = errCap.text();
  r.outTruncated = outCap.truncated;
  r.errTruncated = errCap.truncated;
  r.outSpill = outCap.spillPath;
  r.errSpill = errCap.spillPath;

  if (timed_out) {
    r.timed_out = true;
    r.timed_out_ms = timeout_ms;
  }
  if (last_signal != 0) r.signalName = shellSignalName(last_signal);
  r.exit_code = last_status;
  return r;
}

class ShellTool {
public:
  std::string execute(const rapidjson::Value& args) {
    // Legacy single-string shell form is REJECTED — that rejection IS the
    // no-shell security model.
    if (args.IsObject() && args.HasMember("command")) {
      return "Error: shell tool does not accept a free-form `command` string "
             "(no shell). Emit {\"bin\":...,\"args\":[...]} or {\"pipeline\":[[...]]}";
    }
    // Exactly one of the three shapes may be set — models kept emitting
    // TWO (e.g. bin+args AND pipeline both in one call) which either
    // silently dropped half or double-ran parts of the command; now it
    // fails loudly instead of guessing.
    const bool hasBin = args.IsObject() && args.HasMember("bin");
    const bool hasPipeline = args.IsObject() && args.HasMember("pipeline");
    const bool hasSequence = args.IsObject() && args.HasMember("sequence");
    if ((int)hasBin + (int)hasPipeline + (int)hasSequence > 1) {
      return "Error: shell tool takes exactly one of `bin`(+`args`), "
             "`pipeline`, or `sequence` — multiple shapes were sent; split "
             "them into separate tool calls.";
    }
    std::vector<Stage> stages;
    if (hasPipeline) {
      if (!args["pipeline"].IsArray() || args["pipeline"].Empty())
        return "Error: `pipeline` must be a non-empty JSON array of arrays";
      for (const auto& stg : args["pipeline"].GetArray()) {
        Stage s;
        if (!stg.IsArray() || stg.Empty())
          return "Error: each pipeline stage must be a non-empty JSON array";
        for (const auto& e : stg.GetArray()) {
          if (!e.IsString()) return "Error: each argv element must be a string";
          s.argv.emplace_back(e.GetString(), e.GetStringLength());
        }
        stages.push_back(std::move(s));
      }
    } else if (hasBin) {
      if (!args["bin"].IsString() || args["bin"].GetStringLength() == 0)
        return "Error: `bin` must be a non-empty string";
      Stage s;
      s.argv.emplace_back(args["bin"].GetString(),
                          args["bin"].GetStringLength());
      if (args.HasMember("args") && args["args"].IsArray())
        for (const auto& a : args["args"].GetArray()) {
          if (!a.IsString()) return "Error: each `args` element must be a string";
          s.argv.emplace_back(a.GetString(), a.GetStringLength());
        }
      stages.push_back(std::move(s));
    } else if (!hasSequence) {
      return "Error: shell tool requires one of `bin`+`args`, `pipeline`, "
             "or `sequence`";
    }

    // background:true — register a background job instead of running the
    // foreground pipeline (dsh tool-bash background parity). Returns the
    // job id immediately; output flows through job_output.
    if (getBool(args, "background")) {
      // THE ACQUIRED COPY (the plugin-ABI race, 2026-12-08): the host
      // re-publishes the registry on the UI thread while this call runs
      // on the worker. A method call straight through the global holds NO
      // reference — the registry could be freed under the call. The
      // acquired copy holds one.
      auto jobs = g_jobs.acquire();
      if (!jobs)
        return "Error: background jobs are not available in this session";
      std::string jerr;
      std::string id;
      if (hasSequence) {
        // THE SEQUENCE BACKGROUND JOB (the operator's 2026-12-23 "can't run
        // bg sequence"): the && stages run ONE AT A TIME in the background
        // (startSequenceJob — stage N+1 only after stage N exits 0, stop at
        // the first failure), each stage's output feeding the job's rings.
        std::vector<std::vector<std::string>> seqArgv;
        for (const auto& stg : args["sequence"].GetArray()) {
          if (!stg.IsArray() || stg.Empty())
            return "Error: each `sequence` stage must be a non-empty JSON array";
          std::vector<std::string> argv;
          for (const auto& e : stg.GetArray()) {
            if (!e.IsString())
              return "Error: each `sequence` argv element must be a string";
            argv.emplace_back(e.GetString(), e.GetStringLength());
          }
          seqArgv.push_back(std::move(argv));
        }
        id = jobs->startSequenceJob(seqArgv, std::string(), jerr);
      } else {
        std::vector<std::vector<std::string>> stageArgv;
        for (const auto& stg : stages)
          stageArgv.push_back(stg.argv);
        if (stageArgv.empty())
          return "Error: background requires one of bin+args / pipeline / "
                 "sequence";
        id = jobs->startShellJob(stageArgv, std::string(), jerr);
      }
      if (id.empty()) return "Error: " + jerr;
      std::ostringstream guid;
      // Output-surfacing contract (2026-10-08 spec): the launch result
      // scripts the notification promise — the model ends its turn and
      // WAITS for the notice (which carries the output tail inline).
      guid << "Background job " << id
           << " started — you will be notified automatically\n"
              "when it completes; the notice will carry the output tail. "
              "Do NOT poll\njob_output while waiting. Briefly tell the "
              "operator what you launched\nand end your turn. "
              "(job_output for full logs mid-run; job_kill to stop.)";
      // THE STRUCTURED LAUNCH ENVELOPE ✓: the job's id rides as DATA
      // (job_id ✓) — the engine reads it from here (parsed, never matched
      // as text ✓) and the transcript ties the launch row to the job ✓
      // (the settle event carries the same id ✓).
      rapidjson::Document env;
      env.SetObject();
      auto& alloc = env.GetAllocator();
      env.AddMember("background", makeBool(true), alloc);
      env.AddMember("job_id", makeString(id, alloc), alloc);
      env.AddMember("status", makeString("running", alloc), alloc);
      env.AddMember("message", makeString(guid.str(), alloc), alloc);
      return serializeJson(env);
    }

    // unix `&&`: run each stage to completion, in order, and stop at the
    // first non-zero exit — each stage runs independently (no pipes between
    // them). Output concatenates with a dim-ish per-stage banner.
    std::vector<int> seqCodes;
    std::string aggOut, aggErr;
    std::vector<std::string> outSpills, errSpills;
    bool timedOut = false;
    bool seqDetached = false;
    long timedOutMs = 0;
    std::string signalName;  // first non-empty stage signal wins
    int finalCode = 0;
    if (hasSequence) {
      for (const auto& stg : args["sequence"].GetArray()) {
        Stage s;
        if (!stg.IsArray() || stg.Empty())
          return "Error: each `sequence` stage must be a non-empty JSON array";
        for (const auto& e : stg.GetArray()) {
          if (!e.IsString())
            return "Error: each `sequence` argv element must be a string";
          s.argv.emplace_back(e.GetString(), e.GetStringLength());
        }
        auto res = runPipeline({s});
        int code = (res.stageExitCodes.empty() ? res.exit_code
                                               : res.stageExitCodes.front());
        seqCodes.push_back(code);
        // In-band truncation notices per stage (streamText parity) + spill
        // path collection so the sequence envelope exposes recovery info.
        if (res.outTruncated && !res.outSpill.empty())
          outSpills.push_back(res.outSpill);
        if (res.errTruncated && !res.errSpill.empty())
          errSpills.push_back(res.errSpill);
        if (!res.out.empty()) {
          aggOut += res.outTruncated
              ? res.out + "\n[output truncated; full output: " +
                    (res.outSpill.empty() ? std::string("(unavailable)")
                                           : res.outSpill) + "]"
              : res.out;
          if (aggOut.back() != '\n') aggOut += "\n";
        }
        if (!res.err.empty()) {
          // Prefix stderr with a stage marker so the model can tell WHICH
          // sub-command talked (no silent interleave).
          aggErr += res.errTruncated
              ? res.err + "\n[output truncated; full output: " +
                    (res.errSpill.empty() ? std::string("(unavailable)")
                                           : res.errSpill) + "]"
              : res.err;
          if (aggErr.back() != '\n') aggErr += "\n";
        }
        timedOut = timedOut || res.timed_out;
        if (res.timed_out) timedOutMs = res.timed_out_ms;
        // THE DETACHED-HOLDER FLAG rides the sequence envelope too — any
        // stage that spawned an escapee marks the whole run (&& stops at
        // the first failure, so later stages may not have run at all).
        seqDetached = seqDetached || res.detached;
        if (signalName.empty()) signalName = res.signalName;
        // Per-stage truncation notices stay in-band (streamText parity)
        // — the sequence aggregation carries each stage's spill notice.
        if (code != 0) { finalCode = code; break; }          // && semantics
        if (res.timed_out) { finalCode = code; break; }
      }
      if (hasSequence) {
        rapidjson::Document out;
        out.SetObject();
        auto& alloc = out.GetAllocator();
        out.AddMember("exit_code", makeInt(finalCode), alloc);
        {
          rapidjson::Value codes(rapidjson::kArrayType);
          for (int c : seqCodes) codes.PushBack(makeInt(c), alloc);
          out.AddMember("stage_exit_codes", codes, alloc);
        }
        out.AddMember("stdout", makeString(aggOut, alloc), alloc);
        out.AddMember("stderr", makeString(aggErr, alloc), alloc);
        out.AddMember("timed_out", makeBool(timedOut), alloc);
        out.AddMember("timed_out_ms", makeInt64(timedOutMs), alloc);
        out.AddMember("detached", makeBool(seqDetached), alloc);
        out.AddMember("signal", makeString(signalName, alloc), alloc);
        if (!outSpills.empty()) {
          std::string joined;
          for (const auto& sp : outSpills) joined += (joined.empty() ? "" : ", ") + sp;
          out.AddMember("stdout_spill", makeString(joined, alloc), alloc);
        }
        if (!errSpills.empty()) {
          std::string joined;
          for (const auto& sp : errSpills) joined += (joined.empty() ? "" : ", ") + sp;
          out.AddMember("stderr_spill", makeString(joined, alloc), alloc);
        }
        // REA recovery (Task 2), sequence shape: the FIRST stdout spill
        // takes the delivery field ✓ (the joined list stays in-band ✓);
        // the stderr-only overflow → the first stderr spill ✓; no spill →
        // NO field ✓ (fail-open ✓).
        if (!outSpills.empty())
          out.AddMember("delivery",
                        deliveryNextForSpill(alloc, outSpills.front()),
                        alloc);
        else if (!errSpills.empty())
          out.AddMember("delivery",
                        deliveryNextForSpill(alloc, errSpills.front()),
                        alloc);
        out.AddMember(
            "shape",
            makeString("sequence (&&-like: stages stop at first failure)",
                       alloc),
            alloc);
        return serializeJson(out);
      }
    }

    auto res = runPipeline(stages);
    if (!res.error.empty()) return "Error: " + res.error;
    rapidjson::Document out;
    out.SetObject();
    auto& alloc = out.GetAllocator();
    out.AddMember("exit_code", makeInt(res.exit_code), alloc);
    // Per-stage codes: index i -> stage i's exit. The model can then tell
    // which stage of a pipeline failed/succeeded rather than inferring from
    // the final stage only (the no-feedback gap).
    {
      rapidjson::Value stageCodes(rapidjson::kArrayType);
      for (int code : res.stageExitCodes) stageCodes.PushBack(makeInt(code), alloc);
      out.AddMember("stage_exit_codes", stageCodes, alloc);
    }
    // First-cause fields (dsh ShellRunResult parity): timedOut/signal/exit
    // are independent; a command that trapped TERM and exited 0 still
    // reports timed_out + signal so a cut-short run never reads as clean.
    out.AddMember("timed_out", makeBool(res.timed_out), alloc);
    out.AddMember("timed_out_ms", makeInt64(res.timed_out_ms), alloc);
    out.AddMember("signal", makeString(res.signalName, alloc), alloc);
    // THE DETACHED-HOLDER FIELD (the 2026-12-15 audit, P1): true when a
    // process left the group and still holds the output pipe — the stages'
    // exits are real but the run is not clean. Always present (a `false`
    // is a POSITIVE all-stages-accounted-for, not a missing field).
    out.AddMember("detached", makeBool(res.detached), alloc);
    out.AddMember("stdout_truncated", makeBool(res.outTruncated), alloc);
    out.AddMember("stderr_truncated", makeBool(res.errTruncated), alloc);
    if (!res.outSpill.empty())
      out.AddMember("stdout_spill", makeString(res.outSpill, alloc), alloc);
    if (!res.errSpill.empty())
      out.AddMember("stderr_spill", makeString(res.errSpill, alloc), alloc);
    // REA recovery (Task 2): the executable paging call ✓ — stdout's spill
    // takes the field (the in-band notice already names BOTH ✓); the
    // stderr-only overflow points at the stderr spill ✓; no spill → NO
    // field ✓ (fail-open: a best-effort spill that could not open adds
    // nothing ✓). deliveryNextForSpill builds the ready-made read_file
    // page ✓ — the model never invents the paging arguments ✓.
    if (!res.outSpill.empty())
      out.AddMember("delivery",
                    deliveryNextForSpill(alloc, res.outSpill), alloc);
    else if (!res.errSpill.empty())
      out.AddMember("delivery",
                    deliveryNextForSpill(alloc, res.errSpill), alloc);
    // streamText parity: append the in-band truncation notice so the
    // model sees the recovery path without parsing envelope fields.
    out.AddMember(
        "stdout",
        makeString(res.outTruncated
                       ? res.out + "\n[output truncated; full output: " +
                             (res.outSpill.empty()
                                  ? std::string("(unavailable)")
                                  : res.outSpill) +
                             "]"
                       : res.out,
                   alloc),
        alloc);
    out.AddMember(
        "stderr",
        makeString(res.errTruncated
                       ? res.err + "\n[output truncated; full output: " +
                             (res.errSpill.empty()
                                  ? std::string("(unavailable)")
                                  : res.errSpill) +
                             "]"
                       : res.err,
                   alloc),
        alloc);
    // render.ts marker parity (no sandbox/stopped here): timeout marker
    // first, the detached-process marker, signal marker, then the exit
    // marker LAST.
    {
      rapidjson::Value markers(rapidjson::kArrayType);
      if (res.timed_out)
        markers.PushBack(
            makeString("[timed out after " +
                           std::to_string(res.timed_out_ms) + "ms]",
                       alloc),
            alloc);
      if (res.detached) {
        markers.PushBack(
            makeString("[a detached process left the group and still holds "
                       "the output pipe — it may still be running]",
                       alloc),
            alloc);
      }
      if (!res.signalName.empty()) {
        markers.PushBack(
            makeString("[killed by signal: " + res.signalName + "]", alloc),
            alloc);
      } else if (res.exit_code != 0) {
        markers.PushBack(
            makeString("[exit code: " + std::to_string(res.exit_code) + "]",
                       alloc),
            alloc);
      }
      out.AddMember("markers", markers, alloc);
    }
    return serializeJson(out);
  }
};

}  // namespace

extern "C" void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs) {
  g_jobs.publish(std::move(jobs));
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return ShellTool().execute(args);
}

// job_registry.cpp — see job_registry.h for the port contract. Worker-
// thread-only by design (actor rule); no locks anywhere in this file.

#include "tools/job_registry.h"
#include "tools/child_exit_fd.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <ctime>

#include "core/logger.hpp"
// The BINARY GATE for the settle notice's tails (the 2026-12-12 I3 fix ✓)
// — the same content-decided guard the tool result uses ✓.
#include "core/tool_output.h"

// POSIX process environment at TRANSLATION-UNIT scope: the extern must sit
// OUTSIDE every named namespace to bind to libc's symbol (a
// namespace-scope extern declares a new member and links nowhere — the
// same lesson as builtin_tools.cpp).
extern char** environ;

namespace nexus {

namespace {

std::string joinLabel(const std::vector<std::vector<std::string>>& stages) {
  std::string out;
  for (std::size_t i = 0; i < stages.size(); ++i) {
    if (i) out += " | ";
    for (std::size_t k = 0; k < stages[i].size(); ++k) {
      if (k) out += " ";
      out += stages[i][k];
    }
  }
  return out;
}

std::string shellSignalName(int sig) {
  switch (sig) {
    case SIGHUP: return "HUP";   case SIGINT: return "INT";
    case SIGQUIT: return "QUIT"; case SIGILL: return "ILL";
    case SIGABRT: return "ABRT"; case SIGFPE: return "FPE";
    case SIGKILL: return "KILL"; case SIGSEGV: return "SEGV";
    case SIGPIPE: return "PIPE"; case SIGALRM: return "ALRM";
    case SIGTERM: return "TERM"; default: return "SIG" + std::to_string(sig);
  }
}

long long nowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

/// Drop the orphaned UTF-8 continuation bytes at the FRONT of a byte-sliced
/// tail ✓ (the 2026-12-12 review: a slice can start MID-GLYPH ✓ — the head
/// then decodes as garbage ✓, and for the settle tails the binary gate would
/// replace the WHOLE legitimate text with the omission marker ✓). A glyph is
/// at most 4 bytes ✓, so ≤3 steps reach a lead byte ✓ or ASCII ✓.
void trimLeadingUtf8Continuation(std::string& tail) {
  std::size_t trim = 0;
  while (trim < 3 && tail.size() > trim + 1) {
    const unsigned char b = static_cast<unsigned char>(tail[trim]);
    if ((b & 0xC0) != 0x80) break;  // lead or ASCII
    ++trim;
  }
  if (trim) tail.erase(0, trim);
}

void scrubNexusEnvInChild() {
  for (std::size_t k = 0; environ[k]; ) {
    if (strncmp(environ[k], "NEXUS_", 6) == 0) {
      const char* eq = strchr(environ[k], '=');
      std::string name(environ[k],
                       eq ? (std::size_t)(eq - environ[k])
                          : strlen(environ[k]));
      unsetenv(name.c_str());
      k = 0;  // unsetenv compacts; rescan
    } else {
      ++k;
    }
  }
}

}  // namespace

std::string jobStatusName(JobStatus s) {
  switch (s) {
    case JobStatus::Running: return "running";
    case JobStatus::Stopping: return "stopping";
    case JobStatus::Completed: return "completed";
    case JobStatus::Killed: return "killed";
    case JobStatus::Failed: return "failed";
  }
  return "?";
}

JobRegistry::~JobRegistry() { killAll(); }

// ---- ring -----------------------------------------------------------------

void JobRegistry::appendChunk(ShellJob& j, const char* data, std::size_t n,
                              JobChannel ch, bool intoStdout) {
  if (n == 0) return;  // dsh: empty appends drop
  if (intoStdout) j.outTotal += n; else j.errTotal += n;
  JobChunk chunk;
  chunk.at = j.total;
  chunk.text.assign(data, n);
  chunk.channel = ch;
  j.total += n;
  j.retained += n;
  j.ring.push_back(std::move(chunk));
  trimRing(j);
}

void JobRegistry::trimRing(ShellJob& j) {
  const std::size_t cap =
      j.status == JobStatus::Running ? kLiveRetainBytes : kSettledRetainBytes;
  while (j.retained > cap && !j.ring.empty()) {
    j.retained -= j.ring.front().text.size();
    j.ring.pop_front();
  }
}

// ---- view -----------------------------------------------------------------

JobView JobRegistry::viewOf(const ShellJob& j) const {
  JobView v;
  v.id = j.id;
  v.kind = j.kind;
  v.label = j.label;
  v.status = j.status;
  v.detail = j.detail;
  v.startedAtMs = j.startedAtMs;
  v.finishedAtMs = j.finishedAtMs;
  v.ringTotal = j.total;
  v.ringEarliest = j.ring.empty() ? j.total : j.ring.front().at;
  if (!j.outSpillPath.empty()) v.spillPaths.push_back(j.outSpillPath);
  if (!j.errSpillPath.empty()) v.spillPaths.push_back(j.errSpillPath);
  return v;
}

// ---- start ----------------------------------------------------------------

JobId JobRegistry::startShellJob(
    const std::vector<std::vector<std::string>>& stages,
    const std::string& labelIn, std::string& error) {
  if (stages.empty() || stages.front().empty()) {
    error = "empty argv";
    return {};
  }
  int live = 0;
  for (const auto& j : jobs_)
    if (j->status == JobStatus::Running || j->status == JobStatus::Stopping)
      ++live;
  if ((std::size_t)live >= kMaxRunningPerOwner) {
    error = "too many running background jobs (" +
            std::to_string(kMaxRunningPerOwner) + " max)";
    return {};
  }

  auto j = std::make_unique<ShellJob>();
  j->kind = "shell";
  j->label = labelIn.empty() ? joinLabel(stages) : labelIn;
  j->owner = ownerSession_;
  j->startedAtMs = nowMs();

  const std::size_t n = stages.size();
  std::vector<std::array<int, 2>> inter(n - 1);
  std::array<int, 2> cap{-1, -1}, errcap{-1, -1};
  auto closeAll = [&]() {
    for (auto& p : inter) { if (p[0] >= 0) close(p[0]); if (p[1] >= 0) close(p[1]); }
    if (cap[0] >= 0) close(cap[0]); if (cap[1] >= 0) close(cap[1]);
    if (errcap[0] >= 0) close(errcap[0]); if (errcap[1] >= 0) close(errcap[1]);
  };
  for (auto& p : inter)
    if (pipe(p.data()) != 0) { error = "pipe() failed"; return {}; }
  if (pipe(cap.data()) != 0) { closeAll(); error = "capture pipe failed"; return {}; }
  if (pipe(errcap.data()) != 0) { closeAll(); error = "stderr pipe failed"; return {}; }

  std::vector<pid_t> children;
  // THE STDIN CONTRACT (2026-11-15 — the operator's live report): stage
  // ZERO gets an EMPTY stdin (/dev/null), exactly like the foreground shell
  // tool. A command that reads stdin must see EOF at once: without this it
  // inherited the agent's still-open TUI stdin — `sed -n '40,300p'` with no
  // filename waited 60 s and was killed. Later stages keep the previous
  // stage's pipe.
  const int devNullFd = open("/dev/null", O_RDONLY);
  for (std::size_t i = 0; i < n; ++i) {
    pid_t pid = fork();
    if (pid < 0) {
      closeAll();
      if (devNullFd >= 0) close(devNullFd);
      for (pid_t ch : children) { kill(-ch, SIGKILL); waitpid(ch, nullptr, 0); }
      error = "fork() failed";
      return {};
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
      scrubNexusEnvInChild();
      std::vector<std::vector<char>> storage;
      std::vector<char*> ptrs;
      storage.reserve(stages[i].size());
      ptrs.reserve(stages[i].size() + 1);
      for (const auto& sa : stages[i]) {
        storage.emplace_back(sa.begin(), sa.end());
        storage.back().push_back('\0');
        ptrs.push_back(storage.back().data());
      }
      ptrs.push_back(nullptr);
      execvp(stages[i].front().c_str(), ptrs.data());
      std::string e = "execvp failed: " + std::string(strerror(errno));
      ssize_t w = write(STDERR_FILENO, e.data(), e.size());
      (void)w;
      _exit(127);
    }
    children.push_back(pid);
  }
  if (devNullFd >= 0) close(devNullFd);  // the parent's copy (the children have their own)

  for (auto& p : inter) { close(p[0]); close(p[1]); }
  close(cap[1]);
  close(errcap[1]);
  int cf = fcntl(cap[0], F_GETFL, 0);
  if (cf >= 0) fcntl(cap[0], F_SETFL, cf | O_NONBLOCK);
  int ef = fcntl(errcap[0], F_GETFL, 0);
  if (ef >= 0) fcntl(errcap[0], F_SETFL, ef | O_NONBLOCK);

  j->children = std::move(children);
  // Child-exit notification (pidfd): the actor's single wait multiplexes
  // these fds, so a child's exit wakes the wait the instant it happens.
  // Without them the job's pipes EOF first and the job would have NO fd
  // left to wake the wait on — the settle notice could be delayed by the
  // whole wait budget (2026-11-15).
  j->pidFds.assign(j->children.size(), -1);
  for (std::size_t i = 0; i < j->children.size(); ++i) {
    if (j->children[i] <= 0) continue;
    int pfd = openChildExitFd(j->children[i]);
    if (pfd >= 0) j->pidFds[i] = pfd;
  }
  j->outFd = cap[0];
  j->errFd = errcap[0];
  j->id = "shell-" + std::to_string(nextShellId_++);
  jobs_.push_back(std::move(j));
  Logger::log("[jobs] started " + jobs_.back()->id + " (" +
              jobs_.back()->label + ")", Logger::INFO, "jobs");
  return jobs_.back()->id;
}

// ---- sequence (&&) jobs ----------------------------------------------------

JobId JobRegistry::startSequenceJob(
    const std::vector<std::vector<std::string>>& stages,
    const std::string& labelIn, std::string& error) {
  if (stages.empty()) {
    error = "empty sequence";
    return {};
  }
  for (const auto& stg : stages)
    if (stg.empty()) {
      error = "empty sequence stage";
      return {};
    }
  int live = 0;
  for (const auto& j : jobs_)
    if (j->status == JobStatus::Running || j->status == JobStatus::Stopping)
      ++live;
  if ((std::size_t)live >= kMaxRunningPerOwner) {
    error = "too many running background jobs (" +
            std::to_string(kMaxRunningPerOwner) + " max)";
    return {};
  }
  auto j = std::make_unique<ShellJob>();
  j->kind = "shell";
  j->isSequence = true;
  j->seqStages = stages;
  j->seqIndex = 0;
  j->label = labelIn.empty() ? joinLabel(stages) : labelIn;
  j->owner = ownerSession_;
  j->startedAtMs = nowMs();
  if (!startSequenceStage(*j)) {
    error = "failed to start the sequence";
    return {};
  }
  j->id = "shell-" + std::to_string(nextShellId_++);
  jobs_.push_back(std::move(j));
  Logger::log("[jobs] started " + jobs_.back()->id + " (sequence: " +
              jobs_.back()->label + ", " +
              std::to_string(jobs_.back()->seqStages.size()) + " stage(s))",
              Logger::INFO, "jobs");
  return jobs_.back()->id;
}

bool JobRegistry::startSequenceStage(ShellJob& j) {
  const std::vector<std::string>& stage = j.seqStages[j.seqIndex];
  if (stage.empty() || stage.front().empty()) return false;
  // FRESH capture pipes for THIS stage. A sequence has NO inter-stage pipes
  // (unlike a pipeline): each stage's stdout/stderr feed the job's rings.
  // The previous stage's outFd/errFd were closed at its reap (the pump
  // closes them once drained), so this stage gets its own.
  std::array<int, 2> cap{-1, -1}, errcap{-1, -1};
  if (pipe(cap.data()) != 0) return false;
  if (pipe(errcap.data()) != 0) {
    close(cap[0]);
    close(cap[1]);
    return false;
  }
  const int devNullFd = open("/dev/null", O_RDONLY);
  pid_t pid = fork();
  if (pid < 0) {
    close(cap[0]);
    close(cap[1]);
    close(errcap[0]);
    close(errcap[1]);
    if (devNullFd >= 0) close(devNullFd);
    return false;
  }
  if (pid == 0) {
    setpgid(0, 0);
    if (devNullFd >= 0) dup2(devNullFd, STDIN_FILENO);
    if (devNullFd >= 0) close(devNullFd);
    dup2(cap[1], STDOUT_FILENO);
    dup2(errcap[1], STDERR_FILENO);
    close(cap[0]);
    close(cap[1]);
    close(errcap[0]);
    close(errcap[1]);
    scrubNexusEnvInChild();
    std::vector<std::vector<char>> storage;
    std::vector<char*> ptrs;
    storage.reserve(stage.size());
    ptrs.reserve(stage.size() + 1);
    for (const auto& a : stage) {
      storage.emplace_back(a.begin(), a.end());
      storage.back().push_back('\0');
      ptrs.push_back(storage.back().data());
    }
    ptrs.push_back(nullptr);
    execvp(stage.front().c_str(), ptrs.data());
    std::string e = "execvp failed: " + std::string(strerror(errno));
    ssize_t w = write(STDERR_FILENO, e.data(), e.size());
    (void)w;
    _exit(127);
  }
  // Parent: keep the read ends, drop the write ends, nonblocking.
  if (devNullFd >= 0) close(devNullFd);
  close(cap[1]);
  close(errcap[1]);
  int cf = fcntl(cap[0], F_GETFL, 0);
  if (cf >= 0) fcntl(cap[0], F_SETFL, cf | O_NONBLOCK);
  int ef = fcntl(errcap[0], F_GETFL, 0);
  if (ef >= 0) fcntl(errcap[0], F_SETFL, ef | O_NONBLOCK);
  j.outFd = cap[0];
  j.errFd = errcap[0];
  j.outOpen = true;
  j.errOpen = true;
  j.children.assign(1, pid);
  j.pidFds.assign(1, -1);
  int pfd = openChildExitFd(pid);
  if (pfd >= 0) j.pidFds[0] = pfd;
  // The first-cause facts belong to the stage that is RUNNING now — reset
  // them so the new stage's reap sets them fresh (the previous stage's
  // facts were already recorded into seqCodes by the pump).
  j.lastExitKnown = false;
  j.lastBySignal = false;
  j.lastExitCode = 0;
  j.lastSignal = 0;
  return true;
}

// ---- pump -----------------------------------------------------------------

void JobRegistry::drainStream(ShellJob& j, int& fd, bool& open, JobChannel ch) {
  if (fd < 0 || !open) return;
  const bool isStdout = ch == JobChannel::Stdout;
  std::array<char, 16384> buf;
  for (;;) {
    ssize_t nrd = read(fd, buf.data(), buf.size());
    if (nrd > 0) {
      // Spill opens at the FIRST byte so it always holds the complete
      // stream (shell-hardening StreamCapture parity).
      int& spill = isStdout ? j.outSpill : j.errSpill;
      std::string& path = isStdout ? j.outSpillPath : j.errSpillPath;
      if (spill < 0) {
        const char* dir = std::getenv("TMPDIR");
        std::string tmpl = std::string(dir && *dir ? dir : "/tmp") +
                           "/nexus-agent-job-XXXXXX";
        std::vector<char> b(tmpl.begin(), tmpl.end());
        b.push_back('\0');
        int fdsp = mkstemp(b.data());
        if (fdsp >= 0) {
          spill = fdsp;
          path = b.data();
        }
      }
      if (spill >= 0) {
        ssize_t w = write(spill, buf.data(), (std::size_t)nrd);
        (void)w;
      }
      appendChunk(j, buf.data(), (std::size_t)nrd, ch, isStdout);
      continue;
    }
    if (nrd == 0) { open = false; return; }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return;
    open = false;  // hard read error — treat as closed
    return;
  }
}

void JobRegistry::collectWaitFds(std::vector<int>& out) const {
  for (const auto& j : jobs_) {
    if (j->status != JobStatus::Running && j->status != JobStatus::Stopping)
      continue;
    if (j->outFd >= 0) out.push_back(j->outFd);
    if (j->errFd >= 0) out.push_back(j->errFd);
    // Child-exit notifications: the pipes EOF a moment before the child is
    // reapable, so these fds are what keeps the wait alive (and the settle
    // prompt) until the exit is actually observed.
    for (int pfd : j->pidFds) if (pfd >= 0) out.push_back(pfd);
  }
}

long long JobRegistry::nextKillDeadlineMs() const {
  long long best = 0;
  auto now = std::chrono::steady_clock::now();
  for (const auto& j : jobs_) {
    if (j->status != JobStatus::Stopping) continue;
    long long ms = (long long)std::chrono::duration_cast<
        std::chrono::milliseconds>(now - j->termAt).count();
    ms = (long long)kTermGraceSeconds * 1000 - ms;
    if (ms < 1) ms = 1;
    if (best == 0 || ms < best) best = ms;
  }
  return best;
}

int JobRegistry::pump() {
  int live = 0;
  for (auto& jptr : jobs_) {
    ShellJob& j = *jptr;
    if (j.status == JobStatus::Running || j.status == JobStatus::Stopping) {
      drainStream(j, j.outFd, j.outOpen, JobChannel::Stdout);
      drainStream(j, j.errFd, j.errOpen, JobChannel::Stderr);
      if (!j.outOpen && j.outFd >= 0) { close(j.outFd); j.outFd = -1; }
      if (!j.errOpen && j.errFd >= 0) { close(j.errFd); j.errFd = -1; }

      // Reap children; the LAST stage's first-cause (exit code / signal)
      // is persisted ON THE JOB at reap time — pump iterations may be
      // separated from the settling one by a drain gap, and per-call
      // locals lost the facts across that gap (2026-09-25).
      for (std::size_t i = 0; i < j.children.size(); ++i) {
        if (j.children[i] <= 0) continue;
        int status;
        pid_t wr = waitpid(j.children[i], &status, WNOHANG);
        if (wr == j.children[i]) {
          j.children[i] = -1;
          if (i < j.pidFds.size() && j.pidFds[i] >= 0) {
            close(j.pidFds[i]);
            j.pidFds[i] = -1;
          }
          if (i == j.children.size() - 1) {
            j.lastExitKnown = true;
            if (WIFEXITED(status)) {
              j.lastExitCode = WEXITSTATUS(status);
              j.lastBySignal = false;
            } else if (WIFSIGNALED(status)) {
              j.lastBySignal = true;
              j.lastSignal = WTERMSIG(status);
            }
          }
        } else if (wr < 0 && errno == ECHILD) {
          j.children[i] = -1;
          if (i < j.pidFds.size() && j.pidFds[i] >= 0) {
            close(j.pidFds[i]);
            j.pidFds[i] = -1;
          }
        }
      }
      bool allReaped = true;
      for (pid_t ch : j.children) if (ch > 0) { allReaped = false; break; }

      // Staged kill escalation (shell-hardening parity).
      if (j.status == JobStatus::Stopping && !j.killSent &&
          std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - j.termAt).count() >=
              kTermGraceSeconds) {
        j.killSent = true;
        for (pid_t ch : j.children) if (ch > 0) kill(-ch, SIGKILL);
      }

      if (allReaped && !j.outOpen && !j.errOpen) {
        if (j.isSequence) {
          // THE STAGE TRANSITION (the sequence's && semantics): the current
          // stage is reaped + drained. Record its exit code, then:
          //   killed mid-run        -> settle Killed
          //   died by signal        -> settle Failed
          //   exited non-zero       -> && stops at the first failure
          //   exited 0, stages left -> start the NEXT stage (no settle)
          //   exited 0, last stage  -> settle Completed
          const int code =
              (j.lastExitKnown && !j.lastBySignal) ? j.lastExitCode : -1;
          j.seqCodes.push_back(code);
          const std::string stageOf =
              " (sequence stage " + std::to_string(j.seqIndex + 1) + "/" +
              std::to_string(j.seqStages.size()) + ")";
          if (j.status == JobStatus::Stopping) {
            std::string detail = j.pendingReason;
            if (j.lastBySignal && j.lastSignal != SIGKILL)
              detail += (detail.empty() ? std::string() : std::string(", ")) +
                        "killed by signal: " + shellSignalName(j.lastSignal);
            settle(j, JobStatus::Killed, detail);
          } else if (j.lastBySignal) {
            settle(j, JobStatus::Failed,
                   "killed by signal: " + shellSignalName(j.lastSignal) +
                       stageOf);
          } else if (j.lastExitKnown && j.lastExitCode != 0) {
            settle(j, JobStatus::Completed,
                   "exit code: " + std::to_string(j.lastExitCode) + stageOf);
          } else if (j.seqIndex + 1 < j.seqStages.size()) {
            // Advance: stage N+1 runs next (the pump re-drives this job —
            // the new child + pidfd wake the actor's wait).
            j.seqIndex++;
            if (!startSequenceStage(j)) {
              settle(j, JobStatus::Failed,
                     "failed to start sequence stage " +
                         std::to_string(j.seqIndex + 1));
            }
          } else {
            settle(j, JobStatus::Completed, "exit code: 0");
          }
        } else if (j.status == JobStatus::Stopping) {
          // Signal beats reason wording when we saw one; dsh keeps the kill
          // reason merged: "[status: killed, <reason>]".
          std::string detail = j.pendingReason;
          if (j.lastBySignal && j.lastSignal != SIGKILL)
            detail += (detail.empty() ? std::string() : std::string(", ")) +
                      "killed by signal: " + shellSignalName(j.lastSignal);
          settle(j, JobStatus::Killed, detail);
        } else if (j.lastExitKnown && j.lastBySignal) {
          settle(j, JobStatus::Failed,
                 "killed by signal: " + shellSignalName(j.lastSignal));
        } else {
          settle(j, JobStatus::Completed,
                 "exit code: " + std::to_string(j.lastExitKnown
                                                    ? j.lastExitCode : 0));
        }
      }
    }
    if (j.status == JobStatus::Running || j.status == JobStatus::Stopping)
      ++live;
  }
  return live;
}

// ---- settle ---------------------------------------------------------------

void JobRegistry::settle(ShellJob& j, JobStatus status, std::string detail) {
  j.status = status;
  j.detail = std::move(detail);
  j.finishedAtMs = nowMs();
  trimRing(j);  // settled cap
  finishSpills(j);
  Logger::log("[jobs] settled " + j.id + " [" + jobStatusName(status) +
              (j.detail.empty() ? "" : ", " + j.detail) + "]",
              Logger::INFO, "jobs");
  if (settleSink_ && j.waiters == 0) {
    // dsh `awaited` parity: a settle that a live model wait observed is
    // delivered by that wait's own read — the notice would only repeat it.
    // Output-surfacing contract (2026-10-08): the notice CARRIES the
    // result inline — status + the last 2048 bytes of the retained ring
    // tail, with the spill path in-band when the stream overflowed the
    // live-retain cap (the shell tool's exact marker shape). The model
    // rarely needs job_output after this.
    // THE STRUCTURED SETTLE ✓: the sink gets the DATA (the status, the
    // exit code, the tails ✓) — no consumer parses a status out of prose ✓.
    JobSettle settle;
    settle.id = j.id;
    settle.kind = j.kind;
    settle.status = status;
    settle.detail = j.detail;
    settle.spillPath = j.outSpillPath;
    // The tail is reconstructed from the ring's STDOUT chunks (the
    // settled ring retains <=16KiB; take the last 2048 bytes of it).
    std::string tail;
    for (const auto& c : j.ring)
      if (c.channel == JobChannel::Stdout) tail += c.text;
    if (tail.size() > 2048) {
      tail = tail.substr(tail.size() - 2048);
      // UTF-8 boundary: a byte-slice can split a multibyte glyph — the
      // head of the tail then renders as garbage (the vendored TUI counts
      // CHARS for exactly this reason). Back up ≤3 bytes to a lead byte.
      trimLeadingUtf8Continuation(tail);
    }
    settle.outTail = nexus::textOnlyOrBinaryMarker(tail);
    // Review finding (2026-10-08): a stderr-only failure must surface its
    // REASON inline — gates and builds error on stderr; a stdout-only
    // tail would hide it. Last 1024 bytes of the retained stderr.
    std::string errTail;
    for (const auto& c : j.ring)
      if (c.channel == JobChannel::Stderr) errTail += c.text;
    if (errTail.size() > 1024) {
      errTail = errTail.substr(errTail.size() - 1024);
      // The SAME boundary rule as the stdout tail (the 2026-12-12 review's
      // MINOR): without it a mid-glyph slice is invalid UTF-8 and the
      // binary gate below would replace a legitimate text tail wholesale.
      trimLeadingUtf8Continuation(errTail);
    }
    // THE BINARY GATE (2026-12-12, the I3 fix ✓): the notice rides into
    // the MODEL's context ✓ (a steer or the next turn ✓) — so a job that
    // printed the ELF header would reproduce the 422 ✓ (the whole guard
    // bypassed ✓). Both tails go through the SAME gate the tool result
    // uses ✓ (the content decides ✓) ✓ — the status, the detail and the
    // framing stay untouched ✓ ✓.
    settle.errTail = nexus::textOnlyOrBinaryMarker(errTail);
    settleSink_(settle);
  }
}

std::string formatJobSettleBody(const JobSettle& settle) {
  // Output-surfacing contract (2026-10-08): the notice CARRIES the result
  // inline — the status + the retained ring tail, with the spill path
  // in-band when the stream overflowed the live-retain cap (the shell
  // tool's exact marker shape). The model rarely needs job_output after
  // this.
  std::string body = "status: " + jobStatusName(settle.status);
  if (!settle.detail.empty()) body += ", " + settle.detail;
  body += "\n";
  if (!settle.spillPath.empty()) {
    body += "[output truncated; full output: " + settle.spillPath + "]\n";
    // REA recovery (Task 5): the executable paging line ✓ — appended
    // in-band, ONLY when the spill path is in-band ✓ (the notice STAYS
    // registry-formatted prose ✓ — a message to the model, not a tool
    // envelope ✓). The JSON part is the SAME builder's args ✓ (the page
    // constants + keys stay ONE source ✓); a copied call works ✓.
    body += "\u2192 page the full log: read_file " +
            deliveryPageArgsJson(settle.spillPath) + "\n";
  }
  body += settle.outTail;
  if (!settle.errTail.empty()) body += "\nstderr:\n" + settle.errTail;
  return body;
}

void JobRegistry::finishSpills(ShellJob& j) {
  // Keep a stream's complete file exactly when that stream overflowed the
  // live-retain cap (the ring evicted bytes); under-cap runs delete it.
  auto finish = [](int& fd, std::string& path, std::uint64_t streamTotal) {
    if (fd < 0) return;
    close(fd);
    fd = -1;
    if (streamTotal <= kLiveRetainBytes) {
      unlink(path.c_str());
      path.clear();
    }
  };
  finish(j.outSpill, j.outSpillPath, j.outTotal);
  finish(j.errSpill, j.errSpillPath, j.errTotal);
}

// ---- model-facing operations ----------------------------------------------

JobRegistry::ShellJob* JobRegistry::find(const JobId& id,
                                         const std::string& caller,
                                         std::string& error) {
  for (auto& j : jobs_) {
    if (j->id != id) continue;
    if (!caller.empty() && !j->owner.empty() && j->owner != caller) {
      error = "job " + id + " belongs to another session";
      return nullptr;
    }
    return j.get();
  }
  error = "no such job: " + id;
  return nullptr;
}

bool JobRegistry::listJobs(const std::string& caller,
                           std::vector<JobView>& out) const {
  out.clear();
  for (const auto& j : jobs_) {
    if (!caller.empty() && !j->owner.empty() && j->owner != caller) continue;
    out.push_back(viewOf(*j));
  }
  return true;
}

bool JobRegistry::readJob(const std::string& caller, const JobId& id,
                          JobRead& out, std::string& error) {
  ShellJob* j = find(id, caller, error);
  if (!j) return false;
  out.chunks.clear();
  out.lossy = false;
  out.job = viewOf(*j);
  if (j->modelCursor < out.job.ringEarliest) out.lossy = true;
  for (const auto& chunk : j->ring) {
    if (chunk.at < j->modelCursor) continue;
    JobChunk c = chunk;
    c.gapBefore = false;
    out.chunks.push_back(std::move(c));
  }
  j->modelCursor = j->total;
  out.hasResult = !j->resultDelivered && !j->result.empty();
  out.result = j->result;
  j->resultDelivered = true;
  return true;
}

bool JobRegistry::readJobWait(const std::string& caller, const JobId& id,
                              int timeout_ms, JobRead& out,
                              std::string& error) {
  ShellJob* j = find(id, caller, error);
  if (!j) return false;
  ++j->waiters;  // settle inside this wait is 'awaited' — notice suppressed
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(timeout_ms);
  for (;;) {
    pump();
    j = find(id, caller, error);  // re-lookup: pump may have settled it
    if (!j) return false;  // defensive: never deref a null here
    bool terminal = j->status == JobStatus::Completed ||
                    j->status == JobStatus::Killed ||
                    j->status == JobStatus::Failed;
    if (terminal) break;
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    // Event-driven wait: this job's pipes + the escalation deadline. poll
    // wakes on fd readiness (new output, EOF) or the remaining time — no
    // slice-sleep polling.
    std::vector<int> fds;
    if (j->outFd >= 0) fds.push_back(j->outFd);
    if (j->errFd >= 0) fds.push_back(j->errFd);
    std::vector<struct pollfd> pfds;
    for (int fd : fds) pfds.push_back({fd, POLLIN, 0});
    int remainMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - now).count();
    if (!pfds.empty()) {
      poll(pfds.data(), (nfds_t)pfds.size(), remainMs);
    } else {
      poll(nullptr, 0, remainMs);  // pure deadline wait (pipes closed, child alive)
    }
  }
  --j->waiters;
  return readJob(caller, id, out, error);
}

std::string JobRegistry::killJob(const std::string& caller, const JobId& id,
                                 const std::string& reason,
                                 std::string& error) {
  ShellJob* j = find(id, caller, error);
  if (!j) return {};
  if (j->status == JobStatus::Completed || j->status == JobStatus::Killed ||
      j->status == JobStatus::Failed)
    return "already-finished";
  j->status = JobStatus::Stopping;
  j->pendingReason = reason.empty() ? "cancelled" : reason;
  j->termAt = std::chrono::steady_clock::now();
  j->termSent = true;
  for (pid_t ch : j->children) if (ch > 0) kill(-ch, SIGTERM);
  Logger::log("[jobs] kill requested " + id + " (" + j->pendingReason + ")",
              Logger::INFO, "jobs");
  return "requested";
}

void JobRegistry::killAll() {
  for (auto& j : jobs_) {
    if (j->status == JobStatus::Running || j->status == JobStatus::Stopping) {
      j->status = JobStatus::Stopping;
      j->termAt = std::chrono::steady_clock::now();
      j->termSent = true;
      for (pid_t ch : j->children) if (ch > 0) kill(-ch, SIGTERM);
    }
  }
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::seconds(kTermGraceSeconds + 1);
  for (;;) {
    pump();
    bool any = false;
    std::vector<int> fds;
    for (const auto& j : jobs_) {
      if (j->status == JobStatus::Running || j->status == JobStatus::Stopping) {
        any = true;
        if (j->outFd >= 0) fds.push_back(j->outFd);
        if (j->errFd >= 0) fds.push_back(j->errFd);
        // Exit notifications: the wait must wake when a child dies, not
        // only when bytes land (the pipes EOF before the exit is reapable).
        for (int pfd : j->pidFds) if (pfd >= 0) fds.push_back(pfd);
      }
    }
    if (!any) return;
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    int remainMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - now).count();
    std::vector<struct pollfd> pfds;
    for (int fd : fds) pfds.push_back({fd, POLLIN, 0});
    if (!pfds.empty()) {
      poll(pfds.data(), (nfds_t)pfds.size(), remainMs);
    } else {
      poll(nullptr, 0, remainMs);
    }
  }
  // Final phase: SIGKILL wave (both the group and the direct child — a
  // trapping child's GRANDCHILDREN die with the group; the direct child
  // dies either way), then a BLOCKING reap — WNOHANG right after the kill
  // can miss the just-dead child under load and leave a transient
  // Stopping that callers read as a failed teardown — then a bounded
  // settle pass so statuses are terminal when killAll returns.
  for (auto& j : jobs_) {
    if (j->status == JobStatus::Running || j->status == JobStatus::Stopping) {
      j->killSent = true;
      for (pid_t ch : j->children) {
        if (ch > 0) {
          kill(-ch, SIGKILL);
          kill(ch, SIGKILL);
        }
      }
    }
  }
  for (auto& j : jobs_) {
    if (j->status == JobStatus::Running || j->status == JobStatus::Stopping) {
      for (pid_t ch : j->children) {
        if (ch > 0) {
          int st;
          while (waitpid(ch, &st, 0) < 0 && errno == EINTR) {
          }
        }
      }
    }
  }
  // The blocking reap above bypassed the pump's per-child cleanup — close
  // the exit-notification fds here so none leaks.
  for (auto& j : jobs_) {
    for (std::size_t i = 0; i < j->pidFds.size(); ++i) {
      if (j->pidFds[i] >= 0) { close(j->pidFds[i]); j->pidFds[i] = -1; }
    }
  }
  auto settleDeadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(1);
  while (pump() > 0 &&
         std::chrono::steady_clock::now() < settleDeadline) {
    poll(nullptr, 0, 10);
  }
}

}  // namespace nexus

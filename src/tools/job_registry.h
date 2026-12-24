#ifndef NEXUS_JOB_REGISTRY_H
#define NEXUS_JOB_REGISTRY_H

// Background job runtime — C++17 port of deepseek-harness packages/jobs
// (docs/subsystems/jobs.md as the contract source), 2026-09-24. Landing 5
// of plans/2026-09-22-deepseek-ports.md.
//
// What a "job" is here: ONE registered unit of long-running work with a
// registry-issued `<kind>-N` id, a bounded output ring, and a terminal
// outcome. Today the only producer kind is `shell` (the shell tool's
// background:true shape); the API is generic because #6 (subagent
// spawn/fork) registers jobs of kind `subagent` through the same seams.
//
// THREADING CONTRACT (the actor rule, AGENTS.md): the registry is
// WORKER-THREAD-ONLY. Every method — pump(), start/read/kill/list — runs
// on the Agent worker thread (tool execution, the processAsyncBatch pump
// call, or the settle-sink mailbox enqueue). No internal locking; a caller
// that reaches in from another thread violates the design, not a data
// race waiting to happen. The settle sink is invoked ON the worker thread
// and must marshal (Agent enqueues a PromptRequest — thread-safe by
// MessageQueue contract).
//
// Ported semantics (dsh parity, trimmed to what this codebase runs):
//   * ids: `<kind>-N` — predictable; access is fenced by OWNER SESSION,
//     not secrecy (JobRegistry list/read/kill all take the caller's
//     session; a session sees exactly its own jobs).
//   * ring: one bounded output ring per job. Chunks carry ABSOLUTE
//     offsets that never move; retention drops the OLDEST bytes past the
//     live cap (256KiB) and trims to the settled cap (16KiB) at settle.
//     The model's consuming cursor (job_output) and the ring never
//     disturb each other; reads below the retained window are lossy
//     (flagged, never an error) and name the job's spill files.
//   * channels: stdout/stderr reach the model (stderr in a marked
//     section); `log` is producer narration and NEVER reaches the model.
//   * settlement is first-wins and terminal: one status (completed |
//     killed | failed) + a detail line ("exit code: 3", a kill reason
//     merged in). A settle released by the model's own job_output wait
//     is 'awaited' — no completion notice follows (the wait's read
//     already carried it).
//   * settle notice delivery: the Agent wires settleSink to deliver the
//     notice to the model — as a STEER into the live turn when a turn is
//     running (2026-11-11: the model sees the result at the next step
//     boundary, before any prompt queued behind it), else as a synthetic
//     PromptRequest so an UN-awaited settle surfaces as the next user turn
//     (dsh wakeup parity). The routing rule lives in
//     src/core/settle_route.h. The notice's FINAL type is a
//     `developer/message` event in the typed log (the environment
//     speaking, not the operator) — until that port lands it rides as a
//     user-role message.
//   * admission: max 10 running+stopping jobs per owner (dsh default).
//   * NOT ported: remote/browser roster streams, JobEvent fan-out
//     (our consumers are in-process), controller attach (no remote), the
//     pump-cadence config (fixed 150ms idle wake), wait() as a separate
//     API (folded into job_output's wait flag with its own pump loop).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nexus {

// ---- ids / status ---------------------------------------------------------

using JobId = std::string;          // "<kind>-N"
using JobKind = std::string;        // "shell" | "subagent" (opaque namespace)

enum class JobStatus {
  Running,
  Stopping,    // kill requested, awaiting child teardown
  Completed,   // finished (exit code lives in detail; non-zero IS completed)
  Killed,      // killed by request (user or model) or teardown
  Failed,      // infrastructure break (spawn/pipe error)
};

std::string jobStatusName(JobStatus s);  // "running" | ... (stable strings)

/// A settled job's RESULT — the STRUCTURED form ✓ (the status, the exit
/// code, the spill path, the output tails). The settle sink receives this
/// struct, NOT a rendered string ✓: every consumer formats what it needs
/// (the model's notice body ✓, the transcript's row flip ✓) and nobody
/// parses a status back out of prose ✓.
struct JobSettle {
  JobId id;
  JobKind kind;                            // "shell" | "subagent"
  JobStatus status = JobStatus::Completed;
  std::string detail;                      // "exit code: 0" ✓ — the reason
  std::string spillPath;                   // the complete-stream file ("" = none)
  std::string outTail;                     // the last 2048 bytes of stdout
  std::string errTail;                     // the last 1024 bytes of stderr
};

/// The MODEL's notice body for a settled job — the registry's format ✓
/// (status + the inline tails + the spill path ✓). The output-surfacing
/// contract (2026-10-08): the notice CARRIES the result inline ✓.
std::string formatJobSettleBody(const JobSettle& settle);

// ---- ring -----------------------------------------------------------------

enum class JobChannel { Stdout, Stderr, Log };

struct JobChunk {
  std::uint64_t at = 0;   // absolute offset of the chunk's first byte
  std::string text;       // exactly as appended (tail-trimmed by retention)
  JobChannel channel = JobChannel::Stdout;
  bool gapBefore = false; // bytes immediately before this chunk were lost
};

// ---- view / read (dsh JobView + JobRead parity) ---------------------------

struct JobView {
  JobId id;
  JobKind kind;
  std::string label;      // one-line model-facing label (the command)
  JobStatus status = JobStatus::Running;
  std::string progress;   // producer's live line; cleared at settle
  std::string detail;     // terminal reason, kill reason merged in
  long long startedAtMs = 0;
  long long finishedAtMs = 0;  // 0 while live
  // Ring coordinates: total = offset the next chunk starts at; earliest =
  // oldest retained byte (>0 once retention dropped the head).
  std::uint64_t ringTotal = 0;
  std::uint64_t ringEarliest = 0;
  std::vector<std::string> spillPaths;  // complete-stream files (job order)
};

struct JobRead {
  std::vector<JobChunk> chunks;  // since the model cursor, offset order
  bool lossy = false;            // cursor fell below the retained window
  bool hasResult = false;        // result consumed by THIS read (once)
  std::string result;
  JobView job;
};

// ---- registry -------------------------------------------------------------

class JobRegistry {
 public:
  // Settle sink: invoked ON THE WORKER THREAD when a job settles UNAWAITED
  // (no model wait was released by it). Receives the STRUCTURED settle ✓
  // (the status, the exit code, the tails ✓) — the Agent enqueues the
  // notice PromptRequest and the transcript flips the launch row ✓.
  using SettleSink = std::function<void(const JobSettle&)>;

  static constexpr std::size_t kLiveRetainBytes = 256 * 1024;
  static constexpr std::size_t kSettledRetainBytes = 16 * 1024;
  static constexpr std::size_t kMaxRunningPerOwner = 10;
  static constexpr int kPumpIdleWakeMs = 150;   // dsh pumpPollMs default
  static constexpr int kTermGraceSeconds = 2;   // staged-kill grace

  JobRegistry() = default;
  ~JobRegistry();  // kills+reaps any live children (teardown parity)

  void setSettleSink(SettleSink sink) { settleSink_ = std::move(sink); }
  // Owner session for tools that run on the worker without an explicit
  // session (the Agent updates this on setSession — RememberTool pattern).
  void setOwnerSession(const std::string& s) { ownerSession_ = s; }
  const std::string& ownerSession() const { return ownerSession_; }

  // Start a background shell job: argv stages like the foreground shell tool
  // (single | pipeline). Returns the job id; `error` set on refusal
  // (admission cap, bad shape). The label is the one-line model-facing
  // command string.
  JobId startShellJob(const std::vector<std::vector<std::string>>& stages,
                      const std::string& label, std::string& error);

  // Start a SEQUENCE (&&) background job: the stages run ONE AT A TIME
  // (stage N+1 only after stage N exits 0; the run stops at the first
  // failure), each stage's stdout/stderr feeding the job's rings. Unlike
  // startShellJob (a concurrent pipeline with inter-stage pipes), a sequence
  // has no pipes between stages — pump()'s reap drives the stage
  // transitions. Returns the job id; `error` set on refusal (admission cap,
  // bad shape). The label is the one-line model-facing command string.
  JobId startSequenceJob(const std::vector<std::vector<std::string>>& stages,
                         const std::string& label, std::string& error);

  // Live read-fds (stdout/stderr capture pipes of Running/Stopping jobs)
  // for the worker's single blocking wait — the event loop registers them
  // as CURL_WAIT_POLLIN entries so job output wakes it the moment bytes
  // land. No pump cadence: pumping happens on wake.
  void collectWaitFds(std::vector<int>& out) const;

  // Milliseconds until the earliest staged-kill grace expiry among
  // Stopping jobs (TERM sent, KILL pending); 0 when none. The event loop
  // folds this into its single wait as the escalation deadline.
  long long nextKillDeadlineMs() const;

  // Pump every live shell job: drain pipes into rings, reap children,
  // settle finished ones (firing the settle sink for un-awaited settles).
  // Returns the number of jobs still running+stopping — the caller parks
  // the idle loop on a short timeout while this is > 0 (dsh pump cadence).
  int pump();

  int runningCount() const;  // running + stopping, for the idle-loop park

  // Model-facing operations, all fenced by `caller` (session).
  bool listJobs(const std::string& caller, std::vector<JobView>& out) const;
  bool readJob(const std::string& caller, const JobId& id, JobRead& out,
               std::string& error);
  // wait=true: pump locally (worker thread, bounded by timeout_ms) until
  // terminal or timeout; a timed-out wait is NOT an error — out carries
  // the running state. Returns false only on unknown/unauthorized id.
  bool readJobWait(const std::string& caller, const JobId& id, int timeout_ms,
                   JobRead& out, std::string& error);
  // 'requested' | 'already-finished' | '' (unknown/unauthorized -> error)
  std::string killJob(const std::string& caller, const JobId& id,
                      const std::string& reason, std::string& error);

  // Kill everything live (Agent shutdown): TERM wave, grace, KILL wave,
  // reap synchronously. No settle notices (teardown has no reader left).
  void killAll();

 private:
  struct ShellJob {
    JobId id;
    JobKind kind = "shell";
    std::string label;
    std::string owner;
    JobStatus status = JobStatus::Running;
    std::string detail;
    long long startedAtMs = 0;
    long long finishedAtMs = 0;

    // ring
    std::deque<JobChunk> ring;
    std::uint64_t total = 0;      // next chunk's absolute offset
    std::uint64_t retained = 0;   // bytes currently retained in the ring
    std::uint64_t modelCursor = 0;

    // children + pipes
    std::vector<pid_t> children;   // -1 once reaped
    // Child-exit notification fds (pidfd, Linux >= 5.3) — parallel to
    // `children`, -1 when unavailable. The job's pipes reach EOF a moment
    // BEFORE the child becomes reapable; without an exit notification the
    // registry would have no fd left to wake the actor's single wait on,
    // and the job could sit unsettled for the whole wait budget (2026-11-15).
    std::vector<int> pidFds;
    int outFd = -1;               // last stage's stdout (read end)
    int errFd = -1;               // fan-in stderr (read end)
    bool outOpen = true, errOpen = true;

    // kill bookkeeping
    bool termSent = false;
    bool killSent = false;
    std::chrono::steady_clock::time_point termAt{};
    std::string pendingReason;    // kill reason to merge into detail

    // spill files (complete streams; unlinked when that stream stayed
    // under the live-retain cap at settle)
    int outSpill = -1, errSpill = -1;
    std::string outSpillPath, errSpillPath;
    std::uint64_t outTotal = 0, errTotal = 0;   // whole-stream byte counts

    // Settle-notice suppression (dsh `awaited`): a settle that releases a
    // live model wait skips the notice — the wait's read already carried it.
    int waiters = 0;

    // Terminal first-cause facts, captured ON THE JOB at reap time (NOT
    // per-pump-call locals): a child reaped in one pump iteration while its
    // streams were still open would otherwise lose its exit status by the
    // iteration that actually settles — a fast exit under load reported
    // "exit code: 0" for a failing command (2026-09-25).
    bool lastExitKnown = false;
    bool lastBySignal = false;
    int lastExitCode = 0;
    int lastSignal = 0;

    bool resultDelivered = false;
    std::string result;           // unused by shell jobs (subagent #6)

    // SEQUENCE (&&) support (the operator's 2026-12-23 "can't run bg
    // sequence" finding): a sequence job runs its stages ONE AT A TIME —
    // stage N+1 starts only after stage N exits 0, and the run stops at the
    // first failure. A pipeline job (startShellJob) forks all stages at once
    // with inter-stage pipes (| semantics); a sequence job has NO inter-stage
    // pipes (each stage's stdout/stderr feed the job's rings) and pump()'s
    // reap drives the stage transitions (startSequenceStage). `isSequence`
    // gates the pump's transition branch; `seqIndex` is the live stage.
    bool isSequence = false;
    std::vector<std::vector<std::string>> seqStages;  // the && stages
    std::size_t seqIndex = 0;                          // the current stage
    std::vector<int> seqCodes;                         // per-stage exit codes
  };

  void appendChunk(ShellJob& j, const char* data, std::size_t n,
                   JobChannel ch, bool intoStdout);
  void trimRing(ShellJob& j);
  void settle(ShellJob& j, JobStatus status, std::string detail);
  // Drain one stream fd into the job's ring: opens that stream's spill at
  // the first byte (complete-stream guarantee), feeds the ring, closes on
  // EOF/hard error. Returns when no more bytes are available right now.
  void drainStream(ShellJob& j, int& fd, bool& open, JobChannel ch);
  // Fork+execvp the sequence job's CURRENT stage (seqIndex) into fresh
  // capture pipes (outFd/errFd) + a child + a pidfd. pump() calls this to
  // advance a sequence (stage N+1 after stage N exits 0); startSequenceJob
  // calls it for stage 0. Returns false on a fork/pipe failure (the caller
  // settles the job Failed).
  bool startSequenceStage(ShellJob& j);
  JobView viewOf(const ShellJob& j) const;
  ShellJob* find(const JobId& id, const std::string& caller,
                 std::string& error);
  void finishSpills(ShellJob& j);

  std::vector<std::unique_ptr<ShellJob>> jobs_;  // registration order
  int nextShellId_ = 1;
  std::string ownerSession_;
  SettleSink settleSink_;
};

}  // namespace nexus

#endif  // NEXUS_JOB_REGISTRY_H

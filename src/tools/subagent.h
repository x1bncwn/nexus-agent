#ifndef NEXUS_SUBAGENT_H
#define NEXUS_SUBAGENT_H

// One-shot subagent spawn/fork — C++17 port of deepseek-harness
// packages/subagent (docs/subsystems/subagent.md as the contract source),
// landing 6 of plans/2026-09-22-deepseek-ports.md. Scoped per the plan to
// the ONE-SHOT fork: child = LlamaClient with its own session_id, parent
// history copied (INSERT ... SELECT) up to the last complete turn, a
// FILTERED child tool set, maxDepth (default 1) carried in the session's
// KV, ToolEvents forwarded to the parent UI lane.
//
// NOT ported (explicitly out of scope, per the plan's one-shot wording):
// continuable children/Activations, sendMessage between agents, interrupt,
// output schemas, personas, provider/model route selection beyond a simple
// model override, background (run_in_background) delegation.
//
// THREADING (actor rule): run() executes SYNCHRONOUSLY ON THE WORKER
// THREAD, inside the parent's subagent tool call — the same blocking budget
// as the shell tool (the UI's busy state covers the whole run; the parent
// mailbox parks in the event loop while the tool executes). The child
// LlamaClient drives its own bounded tool loop via the synchronous
// generate() path; no new threads anywhere.
//
// Child composition (dsh startInProcessRun parity, adapted):
//   * session: "<parent>-sub-<seq>" — seq durable in the parent's KV so
//     restarts don't collide; touchSession registers it.
//   * depth: parent depth (KV subagent.depth, absent = 0) + 1; refused
//     above maxDepth (default 1). The child ALSO lacks the subagent tool
//     structurally — belt and suspenders.
//   * memory seed: the parent's DURABLE FACTS (the distilled records —
//     selected by SIMILARITY to the child's task ✓) + the parent's
//     checkpoint summary ✓ — as a canonical, sha256-COMMITTED snapshot ✓
//     (the spec §6 ✓ — REA's shape ✓). The commitment is recorded in the
//     child's session ✓ (the format id ✓, the digest ✓, the ledger of
//     what was consumed ✓). It REPLACED the raw history copy ✓ (the
//     parent's whole conversation no longer rides every child ✓ — the
//     tokens ✓, the noise ✓, and the parent's unfinished business ✓).
//   * system prompt: the parent's CURRENT composed prompt (catalog +
//     memories) — a fork inherits context.
//   * tools: registerSubagentChildTools — every builtin EXCEPT ask_user
//     (the parent UI is parked on this tool call; a nested ask would
//     deadlock), subagent (depth), remember (parent-session KV is not the
//     child's to write), and the job tools (the registry is parent-owned).
//   * sinks: ToolEvents forward to the parent UI lane; stream/reply sinks
//     are suppressed (the parent sees one final result, not the child's
//     streaming chatter).

#include <algorithm>
#include <atomic>
#include <functional>
#include <vector>
#include <memory>
#include <string>

#include "core/llama_client.h"
#include "tools/tool_manager.h"

namespace nexus {

class ContextManager;
class SkillManager;
class ToolManager;

/// Apply a child's model override to a config.
///
/// The request body takes the model from the PICKED PROVIDER
/// (Provider::model) — the flat `LlamaConfig::model` is NOT what the
/// endpoint receives. Overriding only the flat field therefore left the
/// child on the parent's model: the live run asked for
/// 'moonshotai/kimi-k3' and the wire carried
/// 'minimaxai/minimax-m3.1-flash' (2026-11-15). The override lands on the
/// flat field AND on every provider in the pool, BEFORE init() builds the
/// pool from it.
///
/// Thread-safety: pure config edit, no shared state.
inline void applySubagentModelOverride(LlamaConfig& cfg,
                                        const std::string& model) {
  if (model.empty()) return;
  cfg.model = model;
  for (auto& p : cfg.providers) p.model = model;
}

/// ONE background child's launch notice — the STRUCTURED facts + the
/// rendered body (the 2026-11-22 bundle, Task 4).
///
/// Each background subagent call owns ITS OWN result body: the body names
/// THAT child (its description + its session) — two same-round calls used
/// to share one combined body (both rows showed the same notice).
///
/// The description + the session ride as FIELDS (not only inside the
/// prose ✓): the caller pairs a body with its call through them ✓ —
/// the tests assert the fields, never the prose ✓ (the operator's rule: no
/// string matching in the tests ✓).
struct BackgroundLaunch {
  /// The child's description (the task's label — the lane's label ✓).
  std::string description;
  /// The child's own session id ("<parent>-sub-<seq>" ✓).
  std::string session;
  /// The rendered notice (the model's tool result ✓).
  std::string body;
};

/// Render ONE background child's launch notice.
///
/// The body keeps the NOTIFICATION PROMISE (the output-surfacing
/// contract, 2026-10-08): the child settles later as a notice, so the
/// model must NOT poll, sleep, or wait for it.
///
/// @param description the child's description (the task's label).
/// @param session the child's own session id ("<parent>-sub-<seq>").
/// @return the notice for THIS child (its fields + its body).
inline BackgroundLaunch backgroundLaunch(const std::string& description,
                                         const std::string& session) {
  BackgroundLaunch out;
  out.description = description;
  out.session = session;
  std::string body = "background subagent launched: " + description;
  if (!session.empty()) body += " (" + session + ")";
  body +=
      ". The child settles later — you will be notified automatically "
      "when it finishes; the notice carries its result. Do NOT poll or "
      "sleep — work on non-overlapping tasks or briefly say what you "
      "launched and end your turn.";
  out.body = std::move(body);
  return out;
}

/// The child's terminal outcome, decoded from the engine's TYPED turn
/// result (2026-12-04, one transport shape).
///
/// The engine hands the child's final reply TYPED: the reply's PROSE plus
/// an explicit `ok` flag. There is NO envelope to parse and no
/// error-prefix heuristic — the flag IS the verdict.
///
///   - ok  -> `text` is the reply's prose (the model's tool result);
///   - !ok -> `error` is the engine's failure text ("Error: boom" or the
///     honest "Error: child produced no output" marker when the failed
///     turn carried no text at all).
///
/// Thread-safety: pure (a copy of the result's strings).
struct ChildOutcome {
  bool ok = false;
  std::string text;   ///< the reply's prose (empty when the turn failed)
  std::string error;  ///< the failure text (empty when the turn succeeded)
};

inline ChildOutcome childOutcome(const LlamaClient::TurnResult& result) {
  ChildOutcome out;
  out.ok = result.ok;
  if (result.ok) {
    out.text = result.reply.content;
  } else {
    out.error = result.reply.content.empty()
                    ? "Error: child produced no output"
                    : result.reply.content;
  }
  return out;
}

/// Append `text` to a progress tail, keeping only the LAST `cap` bytes.
///
/// The tail is the child's MOST RECENT output — the beginning is the
/// least useful part, and the cap is what keeps the status answer
/// bounded (the spec's G2).
inline void appendProgressTail(std::string& tail, const std::string& text,
                                std::size_t cap) {
  tail += text;
  if (tail.size() > cap) tail.erase(0, tail.size() - cap);
}

/// A status row is TERMINAL once its child finished (one way or another).
inline bool isTerminalStatusState(const std::string& state) {
  return state == "settled" || state == "failed" || state == "cancelled";
}

class SubagentRunner {
 public:
  // Absolute delegation-depth cap (dsh depthLimit; default 1 — children
  // may not spawn children).
  static constexpr int kMaxSubagentDepth = 1;

  SubagentRunner(std::shared_ptr<ContextManager> ctx,
                 std::shared_ptr<SkillManager> skills,
                 LlamaConfig parentConfig,
                 std::string pluginLibDir = "tools/lib");
  ~SubagentRunner() = default;
  /// Move-only: the background registry owns live child engines
  /// (unique_ptr members); a copied runner would double-own children.
  SubagentRunner(SubagentRunner&&) = default;
  SubagentRunner(const SubagentRunner&) = delete;
  SubagentRunner& operator=(const SubagentRunner&) = delete;

  // Parent's composed system prompt provider (Agent wires
  // llama_->currentSystemPrompt()).
  void setSystemPromptProvider(std::function<std::string()> fn) {
    systemPromptProvider_ = std::move(fn);
  }
  // Child ToolEvent forwarding to the parent UI lane (Agent wires its
  // existing tool-event path).
  void setToolEventForwarder(
      std::function<void(const LlamaClient::ToolEvent&)> fn) {
    toolEventForwarder_ = std::move(fn);
  }

  /// The child event lane (the 2026-10-26 subagent plan, Task 1): ONE
  /// stream per child carrying its whole visible activity — reasoning
  /// deltas, final text, tool rounds, and the settle — every event
  /// tagged with the child's session id. The one-shot runner previously
  /// suppressed the child's streams entirely (the parent saw one final
  /// result); this lane is what per-child transcript buffers consume
  /// (Task 3) and what navigation shows (Task 4). Emitted on the worker
  /// thread inside the parent's subagent tool call — the UI marshals
  /// via App::post.
  struct ChildEvent {
    enum class Kind { Reason, Text, ToolStart, ToolEnd, Settled, Usage };
    Kind kind = Kind::Reason;
    std::string childSession;  ///< the "<parent>-sub-<seq>" session id
    std::string description;   ///< the delegated task's description
    bool background = false;   ///< true: a detached child (the parent's
                               ///< turn closed; it settles as a notice)
    std::string text;          ///< Reason/Text deltas; the settle body
    LlamaClient::ToolEvent tool;  ///< ToolStart/ToolEnd payloads
    /// The child's own usage counters (Kind::Usage only) — the per-child
    /// gauge's data. TYPED (never parsed out of prose ✓): the child's
    /// `LlamaClient` publishes them through its usage sink ✓.
    LlamaClient::UsageTotals usage;
  };
  /// The child's PERMISSION requests ride the PARENT's channel (opencode's
  /// contract, the operator's ruling 2026-10-28): the operator is asked in
  /// the PARENT session — the child never asks on its own. The forwarder
  /// returns the parent's verdict; the child's call WAITS for it (the
  /// handler may block — the worker parks on the parent's ask promise).
  /// Unset = the child's gated tools run ungated (the pre-2026-10-28
  /// behavior).
  using PermissionFn = std::function<nexus::ToolManager::Permission(
      const std::string& toolName, const rapidjson::Value& args,
      const std::string& childSession, const std::string& description)>;
  void setPermissionForwarder(PermissionFn fn) {
    permissionForwarder_ = std::move(fn);
  }
  /// The tools the children must consult the parent's gate for (the
  /// parent's permissions.gated_tools — the same list, so a child can
  /// never edit a file the parent couldn't).
  void setGatedTools(std::vector<std::string> names) {
    gatedTools_ = std::move(names);
  }

  /// Route every child event to `fn` (unset = the child streams
  /// nowhere, the legacy one-shot behavior).
  void setChildEventSink(std::function<void(const ChildEvent&)> fn) {
    childEventSink_ = std::move(fn);
  }



  /// Wire one child engine's sinks onto the lane: the stream sink
  /// (reasoning/text deltas) plus a tool-event wrapper that TAGS each
  /// event with the child session before forwarding. Shared by the
  /// sync run() path and beginChild (runParallel); call once per child.
  /// `description` rides every event so the UI can label the lane
  /// without a second lookup.
  /// Static so the file-local beginChild helper can use it — the sink is
  /// threaded in explicitly there.
  static void wireChildEventLaneTo(
      LlamaClient& childClient, const std::string& childSession,
      const std::string& description, bool background,
      const std::function<void(const ChildEvent&)>& sink);
  // Active session (the parent the child forks from) — updated by the
  // Agent on setSession, like the jobs/remember scopes.
  void setSession(const std::string& s) { session_ = s; }
  const std::string& session() const { return session_; }

  // Run one child to completion. Returns the model-facing tool result on
  // success; `error` set on refusal/infrastructure failure. Runs the child
  // synchronously (see the threading contract above).
  std::string run(const std::string& description, const std::string& prompt,
                  const std::string& modelOverride, std::string& error);

  /// P3 parallel children: one delegated request/result per wave,
  /// bounded by maxParallel.
  // One delegated request/result pair. callId maps results back to the
  // caller's envelope tool-call id. testApiUrl overrides the child's
  // provider endpoint (TEST-ONLY — production leaves it empty).
  struct ChildRequest {
    std::string callId;
    std::string description;
    std::string prompt;
    std::string model;       ///< optional model override (empty = parent's)
    bool background = false; ///< true: register + return immediately
    std::string testApiUrl;
    /// The dispatch that created this child ✓ ("run" ✓ — the sequential
    /// path ✓ — "parallel" ✓ — the wave ✓; empty = "parallel" ✓). It names
    /// the child session's log tag ✓ (the diagnostics keep telling the
    /// truth about which path ran ✓).
    std::string origin;
  };
  /// Per-child outcome. `body` is the child's final REPLY PROSE (the typed
  /// takeTurnResult contract — never a JSON envelope) or the refusal/error
  /// text when !ok.
  /// tokensIn/Out come from the child instance's usage counters.
  /// `order` = the child's request index: runParallel returns results in
  /// REQUEST order (M2), not callId lexicographic order.
  struct ChildResult {
    std::string callId;
    std::string body;
    bool ok = false;
    long long tokensIn = 0;
    long long tokensOut = 0;
    std::size_t order = 0;
    /// The CHILD's own session id (the "<parent>-sub-<seq>" id ✓). The
    /// completion body names it ✓ — the model's body must identify WHICH
    /// child finished (the 2026-11-22 bundle, Task 4).
    std::string childSession;
  };

  /// BACKGROUND children (the 2026-10-26 plan, Task 2): register the
  /// children and return IMMEDIATELY — the parent's turn closes while
  /// the registry drives them to completion. Each settle emits a
  /// Settled ChildEvent AND one settle NOTICE through this sink (the
  /// Agent routes it: a steer into the live turn when one is running,
  /// else the next user turn — the job-settle pattern, see
  /// src/core/settle_route.h). Called on the worker thread.
  void setSettleSink(std::function<void(const std::string&)> fn) {
    settleSink_ = std::move(fn);
  }
  /// Register children as background lanes and return the tool result
  /// immediately. Live children are bounded by maxParallel_; the rest
  /// queue and promote as lanes free. Empty result + `error` on refusal.
  ///
  /// The result is PER CHILD (the 2026-11-22 bundle, Task 4): each
  /// registered child gets its OWN body (its own description + its own
  /// session + the notification promise) — two same-round calls must not
  /// share one combined body.
  std::vector<ChildResult> runBackground(std::vector<ChildRequest> children,
                                         std::string& error);
  /// One non-blocking drive pass: kick/pump every live child, capture
  /// finishes (Settled + notice), promote queued children. The engine's
  /// top-of-loop hook calls this; its single wait multiplexes the
  /// children's fds (collectBackgroundFds) + deadlines
  /// (backgroundDeadlineMs) so there is no cadence and no polling.
  void pumpBackground();
  /// Any live or queued background child (the idle-wait shortener).
  bool hasBackground() const;

  // === The STATUS surface (2026-12-08) =====================================
  // The main agent's window into the children it launched: each child's
  // state and a bounded tail of what it has streamed so far. The answer
  // is O(children), NEVER O(history) — the state lives in memory and the
  // status view never reads the database.

  /// The progress tail's cap (bytes kept per child) — the STATUS answer
  /// is bounded by construction (the spec's G2).
  static constexpr std::size_t kStatusProgressCap = 4096;
  /// The settled ring's cap (recently-settled children kept answerable).
  static constexpr std::size_t kStatusSettledRingCap = 16;

  /// One child's OBSERVABLE state — the STATUS view, not the transcript.
  ///
  /// The state describes THIS child's turn activity, not the task's
  /// success (the dsh honesty principle): "settled" means the child's
  /// engine finished, not that the answer was good.
  struct ChildStatus {
    std::string childSession;   ///< "<parent>-sub-<seq>"
    std::string description;    ///< the delegated task's label
    std::string state;          ///< queued | running | settled | failed | cancelled
    std::string origin;         ///< "run" | "parallel" | "bg"
    bool background = false;    ///< true: a detached child
    long long elapsedMs = 0;    ///< wall time since the child was registered
    long long tokensIn = 0;     ///< the child's usage counters
    long long tokensOut = 0;
    std::string progress;       ///< the child's own streamed text, BOUNDED
  };

  /// ONE child's registry row (the STATUS view's internal shape). Public
  /// so the pruning helper can be unit-tested without a runner.
  struct StatusEntry {
    std::string childSession;
    std::string description;
    std::string origin;       ///< "run" | "parallel" | "bg"
    bool background = false;
    /// queued | running | settled | failed | cancelled
    std::string state = "queued";
    long long registeredAtMs = 0;  ///< the elapsed-time origin
    long long tokensIn = 0;
    long long tokensOut = 0;
    /// The child's own streamed text, bounded to kStatusProgressCap.
    std::string progress;
  };

  /// The status of every child this runner knows about (live + recently
  /// settled).
  ///
  /// `withProgress` controls the PROGRESS COPY: the summary form does
  /// not need the 4 KiB tails, and copying them for every child made the
  /// answer's cost O(children x 4 KiB) for nothing. The detail form
  /// asks for them.
  ///
  /// The DEFAULT is `true` ✓ — the direct API keeps its original shape
  /// (the snapshot carries the tails ✓); the SUMMARY path opts OUT
  /// explicitly ✓ (the plugin passes `withProgress=false` ✓).
  ///
  /// THREADING: worker-thread-only, like every other runner method — the
  /// caller is the tool loop on the worker. The status read happens INSIDE
  /// the parent's tool call, so it is the SAME thread as the registry
  /// mutations — no lock is needed or wanted.
  std::vector<ChildStatus> statusSnapshot(bool withProgress = true) const;
  /// Kill every background child (App shutdown / the operator's
  /// interrupt): live children finalize as cancelled at the next pump.
  void cancelAllBackground(const std::string& reason);
  /// Interrupt ONE background child (the picker's ctrl+d): the child
  /// finalizes as cancelled at the next pump — its client is torn down
  /// and its settle notice carries the reason. False when the id is
  /// unknown or the child already finished.
  bool cancelBackgroundChild(const std::string& childSession,
                             const std::string& reason);
  /// The live children's poll fds, for the engine's single wait.
  void collectBackgroundFds(std::vector<int>& out);
  /// The earliest live-child deadline in ms (0 = none) — the wait cap.
  long long backgroundDeadlineMs();

  /// Bounds (config subagent.max_parallel / max_depth via Agent).
  void setMaxParallel(int n) { maxParallel_ = n > 0 ? n : 1; }
  void setMaxDepth(int d) { maxDepth_ = d; }

  /// The live concurrency bound (the runner's fallback when no config
  /// value arrives). Test-visible: the default is the operator's 2026-12-13
  /// ruling (eight concurrent children).
  int maxParallel() const { return maxParallel_; }

  /// Run N children concurrently on the CALLER'S thread (the worker, inside
  /// the parent's subagent tool round): waves of maxParallel_, one union
  /// poll over all live children's fds/deadlines, one pump per wake. No
  /// new threads; no mailbox admission (children are externally driven).
  /// `cancel` is checked every pump cycle: aborts with !ok results for
  /// every unfinished child. Depth refusal produces !ok bodies per child
  /// without any dispatch.
  std::vector<ChildResult> runParallel(std::vector<ChildRequest> children,
                                       const std::atomic<bool>& cancel);

  /// THE CHILD'S SEED ✓ — the canonical, committed fact set ✓ (the spec §6
  /// ✓ — REA's shape ✓). The handoff REPLACES the raw history copy ✓: a
  /// child receives the parent's distilled records (selected by SIMILARITY
  /// to its task ✓) + the checkpoint summary ✓ — under hard caps ✓ — and
  /// the set COMMITS to a digest ✓ so the handoff is auditable ✓.
  struct SeedHandoff {
    std::string text;      ///< what the child receives ✓ (empty = nothing ✓)
    std::string formatId;  ///< "nexus-seed-v1" ✓
    std::string digest;    ///< the sha256 commitment ✓
    std::string ledger;    ///< what was consumed ✓ (the ids ✓)
    int entries = 0;       ///< the consumed record count ✓
    bool hasCheckpoint = false;  ///< the parent's checkpoint rode along ✓
  };

  /// Build the child's seed ✓ — the parent's distilled records ✓ (the
  /// similarity selection ✓ — the global scope ✓ — the distilled facts are
  /// the project's ✓) + the parent's checkpoint summary ✓.
  ///
  /// `task` is the child's prompt ✓ — it is the similarity query ✓ (the
  /// child's facts are the ones RELEVANT to its work ✓).
  SeedHandoff buildSeed(const std::string& task) const;

 private:
  /// Shared child-session prep (run() + runParallel): durable seq-named
  /// session, depth KV, and the SEED handoff ✓ (the snapshot ✓ — not the
  /// raw history copy ✓). Empty string + `error` set on failure; `seeded`
  /// reports the consumed record count for logging ✓.
  ///
  /// `description` rides in because THIS is the ONE place a child session
  /// id is minted — so it is also the ONE registration hook for the
  /// status registry ✓ (every dispatch path lands there ✓).
  std::string prepChildSession(int childDepth, long long& seeded,
                               const std::string& tag, const std::string& task,
                               const std::string& description,
                               std::string& error);
  int parentDepth() const;         // KV subagent.depth; 0 when absent
  std::string nextChildSession(std::string& error);

  std::shared_ptr<ContextManager> ctx_;
  std::shared_ptr<SkillManager> skills_;
  LlamaConfig parentConfig_;
  std::string pluginLibDir_;
  std::function<std::string()> systemPromptProvider_;
  std::function<void(const LlamaClient::ToolEvent&)> toolEventForwarder_;
  std::function<void(const ChildEvent&)> childEventSink_;
  std::function<void(const std::string&)> settleSink_;
  PermissionFn permissionForwarder_;
  std::vector<std::string> gatedTools_;
  std::string session_;

  /// One registered background child (Task 2). Live children are driven
  /// by pumpBackground; queued ones wait for a free lane. Worker-thread
  /// only — the registry lives on the runner the worker owns.
  /// Move-only (the engine client is uniquely owned).
  struct BackgroundChild {
    ChildRequest req;
    std::unique_ptr<LlamaClient> client;  ///< null while queued
    std::string childSession;
    bool done = false;
    bool cancelRequested = false;   ///< the operator interrupted THIS child
    std::string cancelReason;
    BackgroundChild() = default;
    BackgroundChild(BackgroundChild&&) = default;
    BackgroundChild& operator=(BackgroundChild&&) = default;
    BackgroundChild(const BackgroundChild&) = delete;
    BackgroundChild& operator=(const BackgroundChild&) = delete;
  };
  std::vector<BackgroundChild> background_;
  std::string backgroundCancelReason_;  ///< non-empty = kill at next pump

  /// THE UNIFIED STATUS REGISTRY (2026-12-08) — one row per child the
  /// runner has minted, on EVERY dispatch path (sequential, parallel
  /// wave, background). It is the STATUS view's source of truth; the
  /// engine's own `background_` registry is a separate concern (the live
  /// children the pump drives).
  ///
  /// Bounded: the terminal (settled) rows are pruned to the newest
  /// kStatusSettledRingCap; the live rows mirror the live children.
  std::vector<StatusEntry> status_;

  /// Register a child in the status registry (the ONE registration hook:
  /// `prepChildSession` — the single place a child session id is minted).
  void registerStatus(const std::string& childSession,
                      const std::string& description, const std::string& origin,
                      bool background);
  /// Move a child to a terminal state ("settled" / "failed" /
  /// "cancelled") and prune the settled ring.
  void finishStatus(const std::string& childSession, const std::string& state);
  /// Mark a child as running (its engine is live).
  void markStatusRunning(const std::string& childSession);

  /// THE PER-CHILD STATUS GUARD (2026-12-10) — RAII insurance against a
  /// PERMANENTLY non-terminal status row.
  ///
  /// The state machine's terminal transitions are explicit calls
  /// (`finishStatus`) — but a child's drive can UNWIND (an exception from
  /// the engine, a sink callback, an allocation failure) before reaching
  /// them. The client is then destroyed with the stack, while the status
  /// row stays "queued"/"running" FOREVER — and the model would see a
  /// child as still alive after its engine is gone.
  ///
  /// The guard closes that hole: it marks the row "failed" during stack
  /// unwinding unless a terminal state was committed explicitly.
  ///
  /// LIFETIME: one guard per child drive ✓ — it holds the runner by
  /// pointer (the runner outlives every child ✓) and the child session id
  /// by value ✓. THREADING: worker-thread-only ✓ — like every other
  /// runner method ✓.
  class StatusGuard {
   public:
    StatusGuard(SubagentRunner& runner, std::string childSession);
    ~StatusGuard();
    StatusGuard(const StatusGuard&) = delete;
    StatusGuard& operator=(const StatusGuard&) = delete;

    /// Commit the child's terminal state ("settled" / "failed" /
    /// "cancelled") — the guard stands down ✓.
    void commit(const std::string& state);
    /// Stand down WITHOUT a terminal state — the child's lifecycle moved
    /// elsewhere ✓ (e.g. a background child that was handed to the
    /// engine's registry ✓, or a pump iteration that left it running ✓).
    void release();

   private:
    SubagentRunner* runner_;
    std::string childSession_;
    bool committed_ = false;
  };
  /// The runner's OWN tap on the child's stream: accumulate the bounded
  /// progress tail and the usage counters.
  void accumulateStatus(const ChildEvent& ev);
  /// The runner's own tap on the child's stream (the status registry's
  /// progress tail + usage counters).
  ///
  /// It rides the child's stream INDEPENDENTLY of the lane ✓ — the lane
  /// is a UI consumer ✓ (it may be absent ✓ — e.g. a headless runner ✓);
  /// the status view must never depend on it ✓.
  std::function<void(const ChildEvent&)> statusTap();
  int maxParallel_ = 8;   // config subagent.max_parallel (the operator's
                          // 2026-12-13 ruling: eight concurrent children)
  int maxDepth_ = 1;      // config subagent.max_depth (replaces the
                          // hardcoded cap for parallel; run() keeps the
                          // static constant for its own gate parity)
};

}  // namespace nexus

/// Prune the status registry's TERMINAL rows to the newest `cap`.
///
/// The oldest terminal rows go first (the model asks about recent
/// children); the LIVE rows are never pruned (they mirror the live
/// children). Free function so the bound is unit-testable without a
/// runner.
inline std::size_t pruneSettledStatus(
    std::vector<nexus::SubagentRunner::StatusEntry>& rows, std::size_t cap) {
  std::size_t terminal = 0;
  for (const auto& e : rows)
    if (nexus::isTerminalStatusState(e.state)) ++terminal;
  if (terminal <= cap) return 0;
  std::size_t drop = terminal - cap;
  const std::size_t before = rows.size();
  rows.erase(std::remove_if(rows.begin(), rows.end(),
                            [&](const nexus::SubagentRunner::StatusEntry& e) {
                              if (!nexus::isTerminalStatusState(e.state))
                                return false;
                              if (drop == 0) return false;
                              --drop;
                              return true;
                            }),
             rows.end());
  return before - rows.size();
}

#endif  // NEXUS_SUBAGENT_H

#ifndef AGENT_CORE_H
#define AGENT_CORE_H

// Agent: the orchestration core. Owns the LLM client, persistence, and tool
// registry; the worker is a spawned actor whose mailbox is the single
// "everything work" queue (prompts, model catalog fetches, etc). Matches the
// concurrent architecture used throughout qt-irc-test —
// concurrency::spawn/send/receive — not ad-hoc threads.
//
// Threading:
//   - Agent::start() -> concurrency::spawn
//   - Agent::submit()/fetchModels()/stop() -> concurrency::send(...)
//   - The worker runs inside the spawned thread's function
//   - Backflow to the UI is via the EventSink callback (which the caller
//     must marshal; nexustui::App::post does this).

#include <atomic>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "config.h"
#include "core/prompt_request.h"
#include "core/settle_route.h"
#include "mcp/mcp_client.h"
#include "core/context_manager.h"
#include "core/llama_client.h"
#include "core/memory_capture.h"
#include "tools/skill_manager.h"
#include "tools/job_registry.h"
#include "tools/subagent.h"
#include "core/messagequeue.hpp"
#include "tools/tool_manager.h"

namespace agent {

struct AgentEvent {
  enum Type {
    ReplyChunk,      // one reply line (envelope messages[] entry)
    BusyChanged,     // arg: "1" processing / "0" idle
    Error,
    Info,            // status notes (non-tool; compaction notes etc.)
    ReasonChunk,     // one streamed reasoning_content delta
    TextChunk,       // one streamed envelope-content delta
    ModelsFetched,   // arg: newline-separated model IDs from GET {base}/models
    AskQuestion,     // model asked the user a question (ask_user); UI answers
    ToolCallStart,   // toolName/toolArg set; UI paints the "● name(args)" row
    ToolCallEnd,     // toolName/toolResult/resultBytes/resultMoreLines/isError
    /// Subagent child lane activity (the 2026-10-26 plan): the per-child
    /// stream (reason/text/tool/settle) routed to the child's OWN
    /// transcript lane. `text` = the Reason/Text/Settle delta/body;
    /// toolName/toolResult = the ToolStart/ToolEnd payload; the child
    /// session rides `childSession`.
    ChildActivity,
    /// A CHILD's tool call is waiting on the operator's permission
    /// verdict (the 2026-10-28 opencode port): the request is owned by
    /// the child, the ROOT session answers it. The UI tints the blocked
    /// command in the child's lane while it is pending.
    ChildPermissionPending,
    /// The pending child permission resolved (allowed/denied/cancelled) —
    /// the lane clears the tint.
    ChildPermissionResolved,
    /// A CHILD's usage counters (the per-child gauge's data ✓ — the
    /// 2026-11-20 lane view): the child's OWN occupancy + its resolved
    /// window ✓. TYPED ✓ (never parsed out of prose ✓). The child's
    /// session rides `childSession` ✓.
    ChildUsage,
    /// A BACKGROUND JOB settled (the job registry's settle sink ✓): the
    /// transcript flips the launch row to "background job <id> — <status>"
    /// ✓ (the completion stays attached to its own job ✓ — the live report:
    /// the notice read as an operator steer, detached from its row ✓).
    JobSettled,
    /// THE CONTEXT COMPACTION'S SUMMARY (the 2026-12-12 B1 ruling): the
    /// engine compacted the context and the summary is CONTENT ✓ — the UI
    /// renders it as a MARKDOWN block and persists it as a transcript row ✓
    /// (the Info channel carries the header note only ✓ — the body never
    /// rides as a dim plain-text line ✓).
    /// `text` = the summary's markdown body ✓ (the raw text ✓ — the
    /// checkpoint framing is the model's copy, not the operator's ✓).
    /// `compactionInTokens` / `compactionOutTokens` = the banner's usage
    /// ("Compaction · 183.3K in · 3.2K out" — the shadowed span's estimated
    /// size and the summary's estimated size ✓ — opencode parity, the
    /// 2026-12-13 live audit ✓).
    CompactionSummary,
  };
  Type type;
  std::string text;

  // ToolCallStart / ToolCallEnd payload (ignored by every other type).
  std::string toolName;
  std::string toolArg;        // start: 1-line args preview
  std::string toolResult;     // end: first-N-lines preview
  std::size_t resultBytes = 0;
  int resultMoreLines = 0;
  bool isError = false;       // end: result is an error
  /// ChildActivity: the lane key + the ChildEvent kind (0 Reason, 1 Text,
  /// 2 ToolStart, 3 ToolEnd, 4 Settled — mirrors SubagentRunner::
  /// ChildEvent::Kind) + the payload in text/toolName/toolArg/toolResult.
  std::string childSession;
  /// ChildActivity: the delegated task's description (the lane's label).
  std::string childDescription;
  /// ChildActivity: true for a DETACHED child (the parent's turn closed;
  /// it settles later as a notice) — the main transcript paints the
  /// "↳ subagent(desc) — running" affordance row for those.
  bool childBackground = false;
  int childKind = -1;
  /// ChildUsage: the child's own usage counters (the per-child gauge's
  /// data ✓ — the focused lane's occupancy + its resolved window ✓).
  nexus::LlamaClient::UsageTotals childUsage;
  /// JobSettled: the job's id ("shell-1") + its status ("completed") + the
  /// reason ("exit code: 0") ✓ — the EVENT's data ✓ (never parsed out of
  /// prose ✓).
  std::string jobId;
  std::string jobStatus;
  std::string jobDetail;
  /// ToolCallStart / ToolCallEnd: the NATIVE tool-call id (the provider's
  /// own id ✓ — empty when the provider sent none ✓). The UI pairs a
  /// result row with ITS OWN call row through this id ✓ — never by
  /// matching prose ✓ (two same-round calls must not share a result row
  /// ✓ — the 2026-11-22 bundle, Task 4 ✓).
  std::string toolCallId;
  /// CompactionSummary: the banner's usage — the shadowed span's estimated
  /// token count ("in") and the summary's estimated token count ("out") ✓.
  /// Zero = unknown (the banner drops the usage suffix ✓).
  long long compactionInTokens = 0;
  long long compactionOutTokens = 0;
};

using EventSink = std::function<void(const AgentEvent&)>;

class Agent {
 public:
  explicit Agent(const Config& cfg);
  ~Agent();

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  // UI wiring. The sink is invoked ON THE WORKER THREAD — recipients must
  // marshal onto their own thread (nexustui::App::post does exactly this).
  // Installs the UI sink and FLUSHES any MCP boot rows queued before the
  // sink existed (the Agent ctor runs connectAll before main.cpp wires
  // the UI; the rows wait here).
  void setEventSink(EventSink sink) {
    sink_ = std::move(sink);
    for (const auto& row : mcpPendingRows_) emitInfo(row);
    mcpPendingRows_.clear();
  }

  // -> mailbox, /compact -> mailbox). Deferred-init fetching and manual-init
  // turn both ride the same queue so ordering with user prompts is preserved.
  // Kick the standard initiation prompt (prompts/init.md) so the agent
  // explores the repo and (over)writes an AGENTS.md at the project root.
  // Asynchronous; runs on the worker mailbox.
  void initProject();

  // Kick a manual context compaction (summarization of current history).
  // Squeezes the session into a single cached summary prefix so subsequent
  // turns can drop old context and keep only the compressed prefix.
  void compactNow();
  /// The /distill verb ✓ (G5 Task 7): forces ONE capture pass over the
  /// current session NOW ✓ — the request rides the CONTROL channel ✓ (the
  /// worker forwards it to the capture thread ✓); the pass reports through
  /// the capture's own log ✓ (Task 8 surfaces it as an Info row ✓).
  void requestDistill();

  /// The STORE ACCESSOR ✓ (Task 12 — the operator surface): the /memory
  /// command lists/deletes records directly ✓ (the store is thread-safe ✓
  /// — dbMutex_ serializes ✓). Non-null after start ✓; the handler guards
  /// anyway ✓.
  nexus::ContextManager* memoryStore() { return ctx_.get(); }

  // Queue a user prompt. Returns false if shutting down.
  bool submit(const std::string& text);

  // --- ask_user round trip -------------------------------------------------
  // When the model calls the `ask_user` tool, the worker blocks inside that
  // tool's execute() on a promise. The tool emits an AskQuestion event; the
  // UI shows the question and hands the answer back through answerAsk(),
  // which fulfills the pending promise directly — the worker resumes where
  // it parked, and the answer becomes the tool's result.
  void answerAsk(const std::string& answer);

  /// Permission gate body (2026-10-13): parks the worker on the ask
  /// promise — same channel as ask_user. Verdicts: y/yes/always/a =
  /// Allowed; the interrupt marker or an EMPTY answer (the UI's "empty
  /// line passes") = Cancelled — NOT a refusal, re-askable next turn
  /// (operator ruling 2026-10-14); anything else = Denied.
  /// Modes (config permissions.mode): "ask" = every call prompts;
  /// "session" = the first approval per tool grants the session;
  /// "yolo" = never consults.
  nexus::ToolManager::Permission requestToolPermission(
      const std::string& toolName, const rapidjson::Value& args);
  /// A CHILD's permission request (the 2026-10-28 opencode port): the
  /// request is owned by the child, but the ROOT session answers it — the
  /// operator is asked in the PARENT (the child's own lane never shows an
  /// approval prompt; it only TINTS the blocked command). `childSession`
  /// + `description` name the requester in the question.
  nexus::ToolManager::Permission requestChildToolPermission(
      const std::string& toolName, const rapidjson::Value& args,
      const std::string& childSession, const std::string& description);
  /// The shared ask body: builds the question, parks the worker on the ask
  /// promise, parses the verdict. `context` names WHO asked (empty = the
  /// parent itself) and rides in the question text.
  nexus::ToolManager::Permission askPermission(const std::string& toolName,
                                                const rapidjson::Value& args,
                                                const std::string& context);
  std::string permissionMode_ = "ask";
  std::set<std::string> permissionGranted_;  ///< session grants (mode=session)

  // Session management: switch the active session (all turns/history are
  // keyed by this). Immediate; takes effect at the next turn.
  void setSession(const std::string& name);

  // Start-time variant: switches AND stamps the session row but assumes the
  // worker isn't running yet. main.cpp uses this for the CLI --session/
  // --resume path before calling start().
  void startWithSession(const std::string& name);

  // Current session name (mostly for the status bar / CLI).
  std::string sessionName() const;

  // Queue a shutdown of the current mailbox and spawns a fresh worker that
  // loads the target session's history. Mainly for CLI --resume.
  void resumeSession(const std::string& name);

  // Refresh the llama's system prompt by appending the session's
  // `agent_memory` block — done at session start to reload memories into the
  // model's world-view.
  void refreshMemorySystemBlock();

  // Seed llama_'s usage counters from the current session's persisted
  // snapshot (agent_memory KV written by LlamaClient::noteUsage_). Called
  // at construction, startWithSession, and setSession so the status-bar
  // gauge shows last-known occupancy instead of 0 until the first request.
  // Missing/corrupt keys leave the counters at 0.
  void seedUsageFromSnapshot();

  // Kick a fetch of the provider's `/models` catalog; results land on the
  // event sink as ModelsFetched / Info. Cheap; OK to call from the UI any
  // time. (No-op when the agent is stopped.)
  void fetchModels();

  // Admin knobs (thread-safe via LlamaClient's internal mutex).
  void setModel(const std::string& m) { llama_->setModel(m); }
  std::string model() const { return llama_->getModel(); }
  // Resolved context window (tokens) for the status-bar gauge.
  long long maxContextTokens() const { return llama_->getMaxContextTokens(); }
  // Session usage snapshot for the status bar (thread-safe).
  nexus::LlamaClient::UsageTotals usageTotals() const {
    return llama_->usageTotals();
  }

  void start();
  void stop();

  // Interrupt the currently-running LLM turn (ESC in the TUI). Sets
  // the cancel flag read by the curl progress callback; generate() unwinds.
  // Operator interrupt (Esc): latch the cancel flag AND nudge the
  // worker awake — the flag is only honored by curl's progress callback,
  // which fires from curl_multi_perform inside the dispatch loop; a silent
  // provider stall would otherwise leave it unchecked (2026-09-25).
  void interrupt() {
    // A pending ask (ask_user / the permission gate) parks the WORKER on
    // its promise — cancel must resolve it with a DENY answer or the ask
    // swallows all input and the interrupt goes dead while it waits (operator
    // report 2026-10-14). The deny refuses the permission; the tool-loop
    // then sees the cancel below and aborts the turn.
    answerAsk("(cancelled)");
    llama_->cancelCurrent();
    if (running_.load())
      concurrency::send(
          inferenceTid_,
          nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                               "cancelNudge"});
  }
  // Steer operator text into the CURRENTLY RUNNING turn (kimi-code's Ctrl+S
  // "steer"). The text bypasses the mailbox (the worker may be deep inside
  // generate()) and lands in LlamaClient's steer queue: the tool loop drains
  // it at the next step boundary and appends it as a user message after the
  // just-finished tool batch's results. If no turn is running the caller
  // should submit() instead — an orphaned steer would wait for the NEXT
  // turn's first boundary.
  void steer(const std::string& text) { llama_->steer(text); }

  /// Interrupt ONE background child (the picker's ctrl+d — the 2026-10-26
  /// plan, Task 4): the request rides the CONTROL channel to the worker
  /// (the registry is worker-thread-only). The child finalizes as
  /// cancelled at the next pump and its settle notice lands as the next
  /// user turn.
  void cancelBackgroundChild(const std::string& childSession) {
    if (!running_.load()) return;
    concurrency::send(
        inferenceTid_,
        nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                             "cancelChild:" + childSession});
  }

 private:
  void run();
  // Control-kind mailbox handling (fetchModels / init / compact verbs).
  // Prompt-kind prompts never reach here — they become engine turns.
  void onControlPayload(const std::string& verb);

  // Shared UI lane for structured tool events (engine sink + subagent
  // forwarder). See agent.cpp.
  void forwardToolEvent(const nexus::LlamaClient::ToolEvent& te);
  /// The child lane forward (Task 3): one ChildActivity event per child
  /// stream event; the UI routes to the child's own transcript lane.
  void forwardChildEvent(const nexus::SubagentRunner::ChildEvent& ce);

  // ask_user plugin trampoline (tool_abi.h): parks the worker on the
  // promise until answerAsk fires. Static ABI shape, `this` in userData.
  static int askTrampoline(const char* question, char* out, int outCap,
                           void* userData);

  // self_prompt plugin trampoline (tool_abi.h): queues a follow-up turn
  // for this agent onto its own mailbox (the agentic self-improvement
  // loop). Static ABI shape, `this` in userData.
  static int selfPromptTrampoline(const char* prompt, void* userData);

  Config cfg_;
  std::shared_ptr<nexus::ContextManager> ctx_;
  std::shared_ptr<nexus::ToolManager> tools_;
  std::unique_ptr<nexus::LlamaClient> llama_;
  std::unique_ptr<mcp::McpClientManager> mcpClients_;  // null = none configured
  std::vector<std::string> mcpPendingRows_;  // boot rows awaiting the sink
  // Skill registry (QT-IRC port + deepseek catalog/body split, see
  // src/core/skill_manager.h). Discovery happens once at construction;
  // the catalog block is composed into EVERY system-prompt rebuild via
  // refreshMemorySystemBlock() so it survives session switches.
  std::shared_ptr<nexus::SkillManager> skills_;
  // Background job registry (dsh packages/jobs port, plans/2026-09-22 #5).
  // Worker-thread-only (actor rule): pumped from processAsyncBatch's top
  // of loop via the JobPumpHook; tools run on the worker; the settle sink
  // enqueues the notice PromptRequest (mailbox send is thread-safe, and
  // the sink itself fires on the worker anyway).
  std::shared_ptr<nexus::JobRegistry> jobs_;
  // One-shot subagent fork runtime (dsh packages/subagent port): runner is
  // worker-thread-owned; run() executes synchronously inside the subagent
  // tool call. The ToolEvent forwarder reuses the parent's UI lane.
  std::shared_ptr<nexus::SubagentRunner> subagents_;
  // The memory CAPTURE (the 2026-11-16 memory system redesign, phase 4 ✓):
  // the distiller thread ✓ — it turns the finished turns into durable
  // memory records ✓. It borrows the context manager and the llama client ✓
  // (raw pointers ✓ — the JOIN contract ✓ is the lifetime guarantee ✓:
  // stop() joins the thread BEFORE those two die ✓, the jobs-registry
  // precedent ✓). Null when the operator turned it off ✓
  // (`inference.memory_capture: false` ✓).
  std::unique_ptr<nexus::MemoryCapture> capture_;

  EventSink sink_;
  // Worker handle: spawn() gives us the routing Tid + the std::thread
  // handle to join at the end.
  concurrency::Tid inferenceTid_;
  std::thread inferenceThread_;
  std::atomic<bool> running_{false};
  /// Whether a prompt turn is currently admitted — the engine's BusyChanged
  /// pairing (true at turn admission, false once the inflight list drains).
  /// Read by the settle routing on the worker: a settle notice that lands
  /// DURING a live turn steers into it (the model sees the result at the
  /// next step boundary) instead of queueing behind other prompts.
  std::atomic<bool> turnLive_{false};

  // Current session name. Everything history-related is keyed by this.
  // Set at construction ( `--resume` / `--session` in main.cpp); mutable so
  // /session in the TUI can switch. Loaded with the session's history at
  // start() / setSession().
  std::string sessionId_;
  void emitInfo(const std::string& text);  // Info event via sink_ (any thread)

  // Ask-user plumbing: the worker thread that asked the question parks on
  // this promise. The UI thread fulfills it via answerAsk(). Only one
  // ask_user call may be pending at a time — the worker is single.
  std::mutex askMutex_;
  std::promise<std::string>* pendingAsk_{nullptr};
  bool askPending_ = false;

  // Self-prompt chain: consecutive self_prompt-queued turns with no
  // operator input in between — bounds the agentic self-improvement loop
  // so a self-directing model can't loop forever. submit() (operator
  // input) resets it to 0. Worker increments (tool execution) + UI reset
  // race harmlessly on the atomic.
  static constexpr int kMaxSelfPromptChain = 8;
  std::atomic<int> selfPromptChain_{0};

  // Set the ask handler on the AskUserTool that was registered at
  // construction. Called once in the ctor after built-ins are registered.
  void wireAskTool();

  // Sessions: history is keyed by this name. If empty at construction,
  // default "main" is used; the CLI sets it from `--session/--resume`
  // before start().
  /// Generate a fresh, unique session id for a boot that carries no
  /// --session/--resume (operator ruling 2026-10-17: there is NO shared
  /// default session — a "main" default silently accumulated the whole
  /// operator's history across every no-flag launch, resurrecting
  /// poisoned rows into every "fresh" start). Shape: s-YYYYMMDD-HHMMSS
  /// (unique per second; readable in /sessions).
  static std::string newSessionId();
};

}  // namespace agent

#endif  // AGENT_CORE_H

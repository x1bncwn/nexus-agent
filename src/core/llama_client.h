#ifndef NEXUS_LLAMA_CLIENT_H
#define NEXUS_LLAMA_CLIENT_H

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <string>
#include <list>
#include <mutex>
#include <memory>
#include <vector>
#include <map>
#include <curl/curl.h>
#include <poll.h>
#include "context_manager.h"
#include "context_compaction.h"
#include "core/assistant_reply.h"
#include "core/json_util.h"
#include "core/repeat_guard.h"
#include "tools/tool_manager.h"
#include "api_key_rotator.h"
#include "http_retry.h"  // RetryHeaderCapture (the 429/5xx header pair)
#include "provider.h"
#include "messagequeue.hpp"  // concurrency::Tid, MessageQueue<PromptRequest>

namespace nexus {

// Forward declaration: processAsyncBatch's mailbox abstraction names it
// without pulling agent.h into every TU. Definition: prompt_request.h.
struct PromptRequest;
class SkillManager;
struct SseState;  // per-attempt SSE fold state; defined in llama_client.cpp
class SubagentRunner;  // P3: the engine groups same-round subagent calls

struct LlamaConfig {
  std::string apiUrl;
  std::string apiKey;                 // primary/active key (back-compat single-key configs)
  std::vector<std::string> apiKeys;   // legacy pool (one URL, multiple keys); superseded by `providers` when non-empty
  std::vector<Provider> providers;    // multi-provider pool; when non-empty, used for 429 rotation across providers
  std::string model;
  /// THE PER-ROLE MODEL DEFAULTS (`inference.role_models`, the
  /// config-interface pass Task 2): role tag → the model its RESERVED
  /// providers run. Applied at load (config.cpp applyProviderBlock): a
  /// role-reserved provider that declares NO explicit `model` takes its
  /// role's model here; an explicit `providers[].model` still wins, and a
  /// GENERAL-pool provider is never touched (its model is the chat
  /// surface's business). Makes the distill pool's small fast model
  /// declarable without hand-editing every provider block.
  std::map<std::string, std::string> roleModels;
  /// Rotation-wide User-Agent for outgoing chat requests. Empty = the
  /// built-in default (Provider::kDefaultUserAgent). Per-provider
  /// `user_agent` overrides it.
  std::string userAgent;
  /// Rotation-wide default for Provider::catalogProvider: the models.dev
  /// provider id this pool serves.
  std::string catalogProvider;
  // double, not float — floats widen to ugly decimal artifacts that
  // upstreams reject (see Provider's comment).
  double temperature = 0.2;
  double topP = 0.7;
  int topK = 20;
  int maxTokens = 8192;
  /// The tool-call loop's outer bound: the number of tool ROUNDS one turn
  /// may run before the engine takes the final (tool-free) step — the
  /// opencode max-steps contract (`MAX_STEPS_PROMPT`, the final answer is a
  /// text-only summary, never an error row). 0 = UNBOUNDED (the operator
  /// opts out of the runaway defense deliberately). Default 128: a long
  /// legitimate task (the live agent's 2026-12-11 turn) must fit, and the
  /// bound must stay.
  int maxToolIterations = 128;
  double presencePenalty = 0.0;
  double frequencyPenalty = 0.0;
  double repetitionPenalty = 1.0;
  int seed = -1;                     // -1 = let server pick (only sent when sendSeed=true)
  // The context window IS the model's context length, in TOKENS — there is
  // no message-count knob. 0 = UNRESOLVED: populated at init/setModel time
  // from the model catalog (the model is authoritative); an explicit
  // `inference.max_context_tokens` is the only override.
  long long maxContextTokens = 0;
  // true iff the operator set inference.max_context_tokens explicitly.
  bool maxContextTokensSet = false;
  // The free buffer below the model's limit: the compaction fires when the
  // context crosses (window - buffer). 0 (the default) means "unset": the
  // buffer is 15% of the window, or 16000 tokens when the window is at
  // least twice that (see context_compaction.h's compactionCeiling).
  long long reservedContextTokens = 0;
  // The memory CAPTURE: the distiller that turns finished turns into
  // durable memory records. ON by default; the operator turns it OFF with
  // `inference.memory_capture: false` when the extra LLM call is unwanted.
  bool memoryCapture = true;
  // The capture's TRIGGER knobs ✓ (G5 Task 7 — claude-code's shape ✓): the
  // distiller fires on ≥N tokens of growth AND ≥M tool calls since the
  // watermark ✓. Defaults = the audit's measured values ✓.
  long long memoryCaptureMinTokens = 5000;
  int memoryCaptureMinToolCalls = 3;
  // The CONDENSE lifecycle ✓ (G1 Task 2's gate): the kill switch + the
  // accumulation knob ✓ (the time gate is the policy's 24h default ✓ —
  // not a config knob per the plan ✓).
  bool memoryCondense = true;
  int memoryCondenseMinNewRecords = 16;
  // The capture's ROLE-FALLBACK escape hatch ✓ (G6): the distill-role
  // reservation is deliberate by default ✓ — a missing role is LOUD +
  // honest ✓ (the span stays, retried ✓). true = the refused call retries
  // on the general chat pool ✓.
  bool memoryCaptureRoleFallback = false;
  // Stream the main tool-loop requests over SSE (deltas → the UI's live
  // thinking/reply blocks). Requests carry stream:true ONLY when this is
  // set (`inference.stream`); the per-provider `sendStream` knob is a
  // capability gate (either false ⇒ non-streaming).
  bool stream = false;
  // Per-provider default for send_stream: mirrors `stream` at parse time
  // (config.cpp applyInference), so `stream: true` makes every provider in
  // the rotation stream unless it opts out with its own send_stream:false.
  bool sendStream = false;
  // Reasoning knobs, rotation-wide defaults: `inference.reasoning_effort` /
  // `inference.reasoning_budget_tokens` / `inference.reasoning_budget_param` /
  // `inference.send_reasoning_budget`; per-provider blocks override.
  std::string reasoningEffort;
  long long reasoningBudgetTokens = 0;
  std::string reasoningBudgetParam;  // "" = no resolvable path, don't send
  bool sendReasoningBudget = false;
  // GLM clear_thinking (rotation-wide default; per-provider overrides):
  // ships chat_template_kwargs.clear_thinking=true for chat scenarios. The
  // send_* gate defaults FALSE — the flag is GLM-specific, so it is opt-in.
  bool clearThinking = false;
  bool sendClearThinking = false;
  // Silent-stream stall budget, SECONDS (rotation-wide default; per-provider
  // overrides). Drives BOTH zombie guards: curl LOW_SPEED_TIME and the
  // appdata (no-visible-delta) clock.
  int stallTimeoutS = 60;
  /// Tool-call carrier, rotation-wide default (per-provider blocks override,
  /// the send_stream idiom). native = the server structures tool_calls and
  /// the response_format is omitted; schema = the model writes the SAME
  /// native assistant message inside response_format. Both ship the tools
  /// catalog and produce the same typed reply + native history.
  ToolCallMode toolCallMode = ToolCallMode::native;
  /// Rotation-wide default for shipping the tools catalog + tool_choice
  /// (per-provider send_tools overrides). True in BOTH modes.
  bool sendTools = true;
  };

class LlamaClient {
public:
  /// Out-of-line (P3): the inflight_ list member would otherwise force
  /// ~InflightRequest — and unique_ptr<SseState>'s dtor — into every TU.
  ~LlamaClient();
  bool init(const LlamaConfig& config);
  /// Raw one-shot LLM call through the main provider pool. Bypasses the
  /// strict-envelope builder + tool-call loop, ships no response_format, and
  /// returns the raw assistant content. Used by context compaction to
  /// produce a plain-prose summary of overflowing history. Reuses
  /// performWithRotation so 429/5xx + provider rotation apply.
  ///
  /// The system prompt is the CALLER'S: the default is the compaction's
  /// neutral "plain prose, no JSON" prompt, but a caller with a different
  /// contract (the memory distiller — its JSON array) must pass its own; the
  /// system prompt outranks the user message.
  ///
  /// A non-empty `role` dispatches the call to the providers RESERVED for
  /// that role (provider blocks carry a `role` tag) instead of the general
  /// chat pool. A role with NO provider is an HONEST error — the call never
  /// silently borrows the chat rotation.
  std::string generateRaw(const std::string& prompt,
                          const std::string& systemPrompt = std::string(),
                          const std::string& role = std::string());

  void setSessionId(const std::string& sessionId) { currentSessionId_ = sessionId; }
  void setContextManager(std::shared_ptr<ContextManager> mgr) { ctxManager_ = mgr; }
  void setToolManager(std::shared_ptr<ToolManager> toolManager);

  /// THE MEMORY-BLOCK INJECTION: on by default (a session's context carries
  /// the operator's facts + the learned records). A SUBAGENT CHILD turns it
  /// OFF — the child's context is the SEED + the task; the seed already
  /// selects the same learned records, so a second copy would duplicate them.
  ///
  /// A structured flag — no session-name heuristic, no DB lookup.
  ///
  /// THREAD-SAFETY: worker-thread-only — set it on the SAME worker that runs
  /// the turn and BEFORE the turn begins. It is a plain flag, NOT atomic: a
  /// cross-thread write would be a data race.
  void setMemoryInjection(bool enabled) { memoryInjection_ = enabled; }

  /// P3: same-round subagent GROUPING. When one envelope carries >= 2
  /// subagent tool_calls, the engine executes them via ONE
  /// SubagentRunner::runParallel (union pump, waves) instead of the
  /// per-call plugin path. Non-owning: the Agent owns the runner; it must
  /// outlive the engine's inflight turns.
  void setSubagentRunner(SubagentRunner* r) { subagentRunner_ = r; }
  void reloadTools();
  void setSystemPrompt(const std::string& prompt);

  // Mutex-guarded copy of the CURRENT composed system prompt (skills catalog
  // + session memories included); the subagent runner seeds the child with it.
  std::string currentSystemPrompt() const;
  bool loadSchema(const std::string& schemaPath);
  void applySchema(const std::string& schemaName);

  // === Reply sink ====================================================
  // The dispatch loop delivers each enveloped reply line through this
  // callback (200ms drip between lines). nexus-agent's UI registers a sink
  // that appends to the transcript.
  //
  // Mutex-guarded; safe to call from any thread before/while
  // processAsyncBatch runs — the loop snapshots it once at entry.
  using ReplySink = std::function<void(const std::string& message)>;
  void setReplySink(ReplySink hook);

  // === Cancel (Esc) wiring ===
  // Interrupt a running turn (called from a UI keypress thread — sets the
  // cancel flag; the in-flight curl progress callback sees it on its next
  // dispatcher tick and aborts the transfer cleanly).
  std::atomic<bool> cancelRequested_{false};
  void cancelCurrent() { cancelRequested_.store(true); }
  void resetCancel() { cancelRequested_.store(false); }
  bool isCancelRequested() const { return cancelRequested_.load(); }

  // === Steer (operator mid-turn injection) ===================================
  // Ctrl+S while a turn is running (kimi-code `steer`): text lands in this
  // queue and the tool loop appends each entry as a user-role message at the
  // NEXT STEP BOUNDARY — after the results of the tool batch that just
  // finished, before the next request is built. A steer arriving while the
  // model is mid-stream waits in the queue; if the turn finishes without
  // consuming it, the NEXT turn drains it at its first step boundary.
  //
  // QUEUE ONLY: submitting during a stream NEVER aborts the in-flight
  // request; the current stream runs to completion and the steer lands as a
  // normal user message at the NEXT REQUEST BOUNDARY — drained in
  // ToolCallPending (after tool results) and at turn close (ParsingReply
  // keeps the turn open while steers are pending).
  void steer(const std::string& text);
  /// Steer an ENVIRONMENT notice (a settle notice): it rides as a developer
  /// message in the typed log (the environment speaking, not the operator)
  /// and as a user message in the request.
  void steerNotice(const std::string& text);
  /// Steer an ENVIRONMENT notice with a UI LABEL — the one line the transcript
  /// shows for it (e.g. "background job shell-1 — delivered to the turn"). The
  /// label is DISPLAY ONLY: the model receives the notice text.
  void steerNotice(const std::string& text, const std::string& label);
  void steer(const std::string& text, bool notice);
  void steer(const std::string& text, bool notice, const std::string& label);

  // Live HTTP flights in the multi engine (maintained by processAsyncBatch).
  // steer() only aborts when this is > 0 — otherwise its abort flags would
  // latch with no completion to consume them (hot re-arm loop at idle).
  std::atomic<size_t> inFlightCount_{0};

  // === Streaming sink (SSE) ====================================================
  // When a request streams (provider sendStream + call asks for it), each
  // reasoning delta and envelope-content delta arrives here LIVE, on the
  // worker thread, as it lands from the wire. UI marshals via App::post.
  struct StreamSink {
    std::function<void(const std::string&)> onReasoning;  // delta.reasoning_content
    std::function<void(const std::string&)> onText;       // delta.content
  };
  void setStreamSink(StreamSink sink);

  // Tool-activity sink: one STRUCTURED event per tool-call start/finish,
  // emitted from inside the tool-call loop on the worker thread. The UI
  // renders these as gutter-bullet transcript rows (claudex pattern): start
  // → "● name(args-preview)" with a pending dot; finish recolors the dot
  // green/red and adds the indented "  ⎿  result" row. Never free-form
  // text — formatting is the UI's job, payload is the core's.
  struct ToolEvent {
    bool start = true;             // true = call about to run, false = done
    std::string name;              // tool name ("read_file", "shell", ...)
    std::string argPreview;  // start only: compact JSON of the args (up to ~64KiB;
                             // may be cut mid-JSON — the UI must tolerate that)
    // finish only: raw result string, truncated at ~8KiB.
    std::string resultPreview;
    std::size_t resultBytes = 0;   // finish only: full result size
    int resultMoreLines = 0;       // finish only: lines past the truncation
    bool isError = false;          // finish only: result begins with "Error:"
    /// finish only: the BACKGROUND JOB's id when the tool launched one
    /// ("shell-1") — read from the tool's STRUCTURED result envelope
    /// ({"background":true,"job_id":"shell-1"}), NEVER by matching text.
    std::string jobId;
    /// The NATIVE tool-call id (the provider's own call id — empty when the
    /// provider sent none). The UI pairs a result row with ITS OWN call row
    /// through this id — never by matching prose.
    std::string callId;
  };
  using ToolEventSink = std::function<void(const ToolEvent&)>;
  void setToolEventSink(ToolEventSink sink);

  // Operator-visible status notes that happen INSIDE the engine and merit
  // UI feedback (automatic context compaction firing, unresolved context window).
  using InfoSink = std::function<void(const std::string&)>;
  void setInfoSink(InfoSink sink);
  /// THE COMPACTION SUMMARY'S CHANNEL (2026-12-12, the B1 ruling): the
  /// summary the engine writes when it compacts the context is NOT a status
  /// note — it is CONTENT (a markdown block the operator reads). It rides its
  /// own sink so the UI can render it as markdown (and persist it as a
  /// transcript row) instead of painting it as a dim plain-text line.
  ///
  /// The body is the summary's markdown TEXT (never a framed envelope — the
  /// checkpoint framing is the model's copy, not the operator's).
  ///
  /// THE TOKEN COUNTS (the 2026-12-13 live audit — opencode's banner): the
  /// compaction request's own size rides with the body so the UI can label
  /// the banner "Compaction · 183.3K in · 3.2K out". `inTokens` is the
  /// shadowed span's estimated size (the context that was summarized away)
  /// and `outTokens` the summary's estimated size (what replaced it) —
  /// ESTIMATES (chars/4), never provider-reported counts ✓ (the raw
  /// summarizer call does not surface its usage block).
  ///
  /// Worker-thread only (the compaction runs on the dispatch loop's thread).
  /// When no sink is wired the engine falls back to the Info sink (the
  /// summary is NEVER dropped).
  using CompactionSink = std::function<void(const std::string& summary,
                                            long long inTokens,
                                            long long outTokens)>;
  void setCompactionSink(CompactionSink sink);
  // Background-job pump hook: called at the TOP of every processAsyncBatch
  // iteration on the worker thread; the callback drains live job pipes/rings
  // and returns the still-running count. NO wake cadence: job pipes are
  // multiplexed into the single curl_multi_wait (JobFdsHook below) —
  // output/EOF wakes the loop the instant bytes land.
  using JobPumpHook = std::function<int()>;
  // Live job read-fds for the single blocking wait (CURL_WAIT_POLLIN set).
  using JobFdsHook = std::function<void(std::vector<int>&)>;
  // ms until the earliest staged-kill grace expiry; 0 when none pending.
  using JobDeadlineHook = std::function<long long()>;
  // Install the job hooks (worker thread calls them; snapshotted once at
  // processAsyncBatch entry like the other sinks).
  void setJobPump(JobPumpHook hook);
  void setJobFdsCollector(JobFdsHook hook);
  void setJobDeadlineProvider(JobDeadlineHook hook);
  /// Background-subagent hooks — the same triple the jobs use: pump at the
  /// loop top, fds + deadline in the single wait. The runner is worker-owned.
  void setSubagentPump(JobPumpHook hook);
  void setSubagentFdsCollector(JobFdsHook hook);
  void setSubagentDeadlineProvider(JobDeadlineHook hook);

  // Resolved context window in tokens (the MODEL's context length, from the
  // catalog in setModel/init; model is authoritative). This is the value the
  // status bar divides against. 0 = unresolved — the UI must surface that.
  long long getMaxContextTokens() const { std::lock_guard<std::mutex> lock(mutex_); return config_.maxContextTokens; }
  void setModel(const std::string& model);
  /// THE CATALOG RESOLVER SEAM (the 2026-12-15 audit, P1 #3): setModel's
  /// context-window resolution runs through this hook, OUTSIDE mutex_ (the
  /// default resolves through the model catalog — a blocking network fetch
  /// on a miss — and must never do that under the lock: the picker calls
  /// setModel on the UI thread and the worker needs the lock for usage
  /// bookkeeping mid-turn). Tests inject a controllable fake. The
  /// signature is (model, catalogProvider) -> catalog window (0 = none).
  using CatalogResolver = std::function<long long(const std::string&,
                                                  const std::string&)>;
  void setCatalogResolver(CatalogResolver resolver);
  /// TEST-ONLY contention probe: try_lock/unlock on the client's mutex_ —
  /// the pin's proof that setModel does not hold the lock across the
  /// resolver (a successful try_lock both proves it and releases it).
  /// Never call from production code.
  bool tryLockMutexForTest();
  void unlockMutexForTest();
  /// Clear the context gauge for a sanctioned shape change (session switch or
  /// model switch): the last response's occupancy belongs to the previous
  /// shape, and the next response re-establishes it. Also drops the measured
  /// prompt baseline so the compaction trigger cannot compare across shapes.
  void resetContextGauge();
  std::string getModel() const { std::lock_guard<std::mutex> lock(mutex_); return config_.model; }

  /// The providers' (role, model) pairs as configured, in order. The
  /// /config UI's per-role model view + the pool-scope pin read this: the
  /// picker sets the CHAT model (the general pool), role-reserved providers
  /// keep their own model / `role_models` default (the operator, 2026-12-24:
  /// "if we update model via picker it should not apply to distill or other
  /// roles").
  std::vector<std::pair<std::string, std::string>> providerRoleModel() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(config_.providers.size());
    for (const auto& p : config_.providers)
      out.emplace_back(p.role, p.model);
    return out;
  }

  // One-shot synchronous GET <first-provider-apiUrl>/models, returning the
  // catalog of model IDs the active pool exposes. Empty on failure.
  std::vector<std::string> listModels();

  // === Usage counters (for the status bar) =================================
  // Uploaded each time an HTTP 200 response carries `usage`. Sync + async
  // paths both accumulate here. Read-only accessors for the UI.
  struct UsageTotals {
    long long inputTokens = 0;   // cumulative uncached prompt tokens
    long long outputTokens = 0;  // cumulative completion tokens
    long long lastInputTokens = 0;   // of the most recent response (uncached)
    long long lastOutputTokens = 0;  // of the most recent response
    long long lastCacheReadTokens = 0;  // cached prefix re-read (already inside
                                         // the prompt; kept for cache reporting)
    /// The most recent response's FULL prompt (uncached + cache read + cache
    /// write) — the legacy `usage.prompt_tokens` snapshot key.
    long long lastPromptTokens = 0;
    /// THE CONTEXT GAUGE: the most recent response's full occupancy, opencode
    /// `contextUsage()` parity (prompt + completion, plus reasoning when the
    /// provider counts it beside completion). NOT monotonic: every response
    /// replaces it, so a compaction's smaller prompt drops the gauge as soon
    /// as the next response reports.
    long long lastContextTokens = 0;
    long long maxContextTokens = 0;  // the RESOLVED window (provider pool's floor,
                                     // the config's value, or the catalog's —
                                     // 0 = unresolved)
  };
  /// The usage sink: called with a SNAPSHOT of the counters after every
  /// request that reported usage.
  ///
  /// It fires on the WORKER thread, OUTSIDE `mutex_` — a callback under the
  /// lock would deadlock.
  using UsageSink = std::function<void(const UsageTotals&)>;
  void setUsageSink(UsageSink sink);
  UsageTotals usageTotals() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usageTotals_;
  }
  /// Seed the counters from a persisted snapshot (agent.cpp setSession /
  /// startWithSession) so a resumed session's gauge shows the last-known real
  /// occupancy instead of 0 until the first request completes. `contextTokens`
  /// is the parity total; the last-response split is unknown, so the
  /// per-response fields start clean. Call AFTER resetContextGauge().
  void seedUsageTotals(long long contextTokens, long long inputTokens,
                       long long outputTokens) {
    std::lock_guard<std::mutex> lock(mutex_);
    usageTotals_.lastContextTokens = contextTokens;
    usageTotals_.inputTokens = inputTokens;
    usageTotals_.outputTokens = outputTokens;
  }

  // === Async multi-handle batch processor ============================
  // A curl_multi_perform-driven dispatch loop. N in-flight prompts share ONE
  // application thread (inferenceTid_) — libcurl's internal poll drives
  // overlapping HTTP transfers, so a slow call on prompt #1 doesn't block
  // prompt #2 from getting its request onto the wire. Zero new application
  // threads: reaping on stop() is curl_multi_cleanup + curl_easy_cleanup.
  // `mailbox` is the inferenceTid_ MessageQueue<PromptRequest>; `running` is
  // the caller-owned run flag — the loop exits when it flips false.
  // `kMaxInflight` is the in-flight cap; defaults to 4 when 0 is passed.
  //
  // `controlSink`: invoked SYNCHRONOUSLY on the dispatch thread for every
  // PromptRequest{Control, verb} popped — engine-adjacent one-shots that run
  // in mailbox order but never become turns. Null => dropped with a WARN.
  //
  // `turnSink(true/false)`: fired on turn admission (busy start) and when the
  // inflight list drains to empty (busy end) — the UI's BusyChanged pairing.
  void processAsyncBatch(concurrency::Tid mailbox,
                         const std::atomic<bool>& running,
                         std::size_t kMaxInflight = 4) {
    processAsyncBatch(mailbox, running, kMaxInflight, {}, {});
  }
  using ControlSink = std::function<void(const std::string&)>;
  using TurnSink = std::function<void(bool)>;
  void processAsyncBatch(concurrency::Tid mailbox,
                         const std::atomic<bool>& running,
                         std::size_t kMaxInflight,
                         ControlSink controlSink, TurnSink turnSink);

  // === External-drive turn API (P3 parallel subagents) ==================
  // Run ONE turn on the CALLER'S thread through the same async state machine
  // processAsyncBatch drives — WITHOUT mailbox admission (the caller's
  // thread-local mailbox is never touched: children pumping on the worker
  // thread must not steal parent messages). The caller (the SubagentRunner
  // union pump) multiplexes many instances: it unions collectWaitFds() across
  // children, polls once, and calls pumpActiveTurn() for every child with
  // activity or an expired nextDeadlineMs(). All engine guards (zombie-SSE,
  // appdata watchdog, 429/5xx rotation, length-continue) apply natively.
  //
  // Lifetime: one active turn per instance (beginTurn returns false if
  // turnActive()); the multi handle is freed ONLY at destruction (a
  // beginTurn after a finished turn REUSES it).
  bool beginTurn(const std::string& prompt);
  /// Active curl sockets for the external turn (poll(2) ready); 0 when
  /// nothing is in flight. NEVER includes a mailbox fd.
  int collectWaitFds(struct pollfd* out, int max);
  /// Milliseconds until the next engine deadline (retry backoff, appdata-
  /// stall, curl timer), or -1 when nothing is pending.
  long long nextDeadlineMs();
  /// One non-blocking drive of the turn state machine (kick, perform,
  /// completions, retry re-arm). Returns true while the turn is live.
  bool pumpActiveTurn();
  bool turnActive() const;  // a beginTurn'd turn has not finished
  /// The finished turn's final content ("" while active). Captured from
  /// the Done path when the request was begun externally.
  /// The terminal turn result, TYPED (no JSON envelope string anywhere):
  /// the reply's prose plus an explicit ok flag — the error-prefix
  /// heuristic ("Error: …" sniffing) is gone with the envelope.
  struct TurnResult {
    nexus::AssistantReply reply;
    bool ok = false;  ///< false = a terminal error the engine emitted
  };
  TurnResult takeTurnResult();

private:
  LlamaConfig config_;
  mutable std::mutex mutex_;

  // === External-drive state (P3) ==========================================
  CURLM* externalMulti_ = nullptr;  // owned; freed on destruction
  TurnResult externalResult_;       // captured at the external Done sites
  struct InflightRequest;
  /// Copy the terminal reply into externalResult_ (the child's only result
  /// is the final prose — a final reply carries no calls by construction).
  void captureExternalResult(const InflightRequest& req);
  /// P3 grouping hook (M8: private, non-owning). Lifetime: the Agent owns
  /// the runner and declares `llama_` BEFORE `subagents_`, so the runner dies
  /// FIRST; ~LlamaClient never dereferences it.
  SubagentRunner* subagentRunner_ = nullptr;

  /// Blocks 3..5.5 of the dispatch loop (kick, perform, completions,
  /// retry re-arm, pre-wait drain) — everything except admission and the
  /// single blocking wait.
  void pumpCore(CURLM* multi, const ReplySink& replySink,
                const TurnSink& turnSink);
  /// Block 0.5: appdata-stall expiry (rotate-once chain). Shared by both.
  void handleAppdataExpiry(CURLM* multi, const ReplySink& replySink,
                           const TurnSink& turnSink);
  /// Per-request setup (the enqueueRequest lambda body, extracted).
  void enqueueRequestImpl(PromptRequest& req, CURLM* multi,
                          const ControlSink& controlSink,
                          const TurnSink& turnSink, bool external);


  // Fresh plain-text summary of `overflow` (oldest-first rows) for
  // a session. THE TYPED LOG is the durable source ✓ — the compaction writes
  // its summary as a `compaction/summary` event and the framed checkpoint
  // rides conversation_history (latestCheckpointSummary reads it back; the
  // shape survives restart — the legacy `compactions` table API was deleted
  // 2026-12-27, the operator's ruling). Returns "" when
  // summarization failed or produced nothing — the caller MUST fall back to
  // the plain sliding window on "".
  // `prevSummary` non-empty = the CONSOLIDATING UPDATE: the previous
  // checkpoint is embedded so the model returns ONE consolidated summary
  // covering both spans — never a stack.
  std::string compactedHistorySummary(const std::string& sessionId,
                                      const std::vector<Message>& overflow,
                                      const std::string& prevSummary = "");

 private:
  std::shared_ptr<ContextManager> ctxManager_;
  std::string currentSessionId_;
  std::shared_ptr<ToolManager> toolManager_;
  /// The memory-block injection rides the system prompt — off for a
  /// subagent child (the seed is its handoff — see setMemoryInjection).
  /// WORKER-THREAD-ONLY — written before the turn, read once per request
  /// build (no synchronization needed — same thread).
  bool memoryInjection_ = true;
  std::string systemPrompt_;
  /// The active response_format block (the manual-envelope schema). A
  /// Document, not a bare Value: it owns its allocator, so a copy taken for
  /// one request stays valid for that request's lifetime.
  rapidjson::Document responseFormat_;
  /// Loaded schema files by name (loadSchema/applySchema). Document is
  /// move-only — entries are deep-copied with CopyFrom on read.
  std::map<std::string, rapidjson::Document> schemas_;

  /// The sink snapshots — taken under `mutex_` so a concurrent setter swap
  /// can't race the in-flight read.
  StreamSink streamSinkSnapshot() const;
  ToolEventSink toolEventSinkSnapshot() const;
  InfoSink infoSinkSnapshot() const;
  CompactionSink compactionSinkSnapshot() const;
  /// The queued-steer count (the turn-close contract reads it).
  size_t steerPending() const;

  // === Async dispatch wiring ============================
  // See the public setter docs for the contract. These are read under
  // mutex_ once at processAsyncBatch entry (the dispatch loop captures
  // local copies before any curl multi work) so concurrent setter calls
  // can't race with a mid-flight request reading stale values.
  ReplySink replySink_;
  // Snapshot for member-context emission without holding mutex_ across curl work.
  ReplySink replySinkSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return replySink_;
  }

  // Streaming sink; snapshot at each request entry so mid-flight setter
  // swaps can't race the curl callback.
  StreamSink streamSink_;
  ToolEventSink toolEventSink_;
  InfoSink infoSink_;
  CompactionSink compactionSink_;
  UsageSink usageSink_;
  JobPumpHook jobPump_;
  JobFdsHook jobFdsHook_;
  JobDeadlineHook jobDeadlineHook_;
  JobPumpHook subagentPump_;
  JobFdsHook subagentFdsHook_;
  JobDeadlineHook subagentDeadlineHook_;
  // The setModel catalog resolver (see the seam's doc above). Read WITHOUT
  // mutex_ — setModel publishes it before any concurrent caller can reach
  // setModel (tests install it right after init, single-threaded), and
  // std::function swap is not atomic, so the setter is init-time-only BY
  // CONTRACT (documented on setCatalogResolver).
  CatalogResolver catalogResolver_;

  // Steer queue (see steer() above) — own mutex; the tool loop drains it
  // without touching mutex_, so no interaction with config locks.
  mutable std::mutex steerMutex_;
  // A queued steer. `notice` marks the ENVIRONMENT's messages (a settle
  // notice) — they ride as developer/message events in the typed log (the
  // operator's steers are user messages).
  struct SteerEntry {
    std::string text;
    bool notice = false;
    std::string label;  // the UI one-liner for a NOTICE (DISPLAY ONLY)
  };
  std::deque<SteerEntry> steerQueue_;

  /// The UI echo for an injected message. A NOTICE (a job/subagent settle)
  /// echoes its LABEL — the environment speaking, NOT the operator's steer
  /// (the operator's steers keep the steer wording).
  void emitSteerEcho(const SteerEntry& entry);
  /// The same echo for a COALESCED group (consecutive operator steers
  /// merged into one user message — the echo carries the merged text).
  void emitSteerEcho(bool notice, const std::string& label,
                     const std::string& text);

  // Cancel flag is in the public block above.

  // Usage accounting (the status bar's counters).
  UsageTotals usageTotals_;

  // THE MEASURED PROMPT BASELINE: the provider's own count of the last
  // request's prompt, and the newest history row id that count covered. The
  // chars/4 heuristic UNDER-estimates dense text, so the provider's exact
  // count is the occupancy baseline; the estimate only covers what was
  // appended after the anchor row.
  //
  // Invalidated on: compaction (the shape changes), a model switch (a
  // different tokenizer) and a session switch (the session guard rejects a
  // foreign measurement).
  struct PromptMeasurement {
    long long promptTokens = -1;   // the provider's reported prompt_tokens
    long long anchorRowId = -1;    // the newest row id that count covered
    std::string sessionId;         // the session the count belongs to
    std::string model;             // the model that counted it
  };
  PromptMeasurement promptMeasurement_;

  // Feed one `usage` object into the session counters (used by the UI
  // status bar). Called from every completion that carries the usage field
  // (sync loop, nudge loop, async batch).
  //
  // `anchorRowId` / `sessionId` / `model` describe the REQUEST that produced
  // this usage: they anchor the measured baseline (above).
  void noteUsage_(const rapidjson::Value& usage, long long anchorRowId = -1,
                  const std::string& sessionId = std::string(),
                  const std::string& model = std::string());

  /// THE USAGE SNAPSHOT PERSISTENCE (the gauge's durable twin): the
  /// per-session usage KV, written after every request's usage. The gauge key
  /// is `usage.context_tokens` (the opencode-parity total); the legacy
  /// `usage.prompt_tokens` key stays current for pre-parity builds.
  ///
  /// THE CALLER HOLDS mutex_ (a nested lock would deadlock).
  void persistUsageSnapshot(const std::string& sessionId);

  /// Publish the counters to the usage sink (the per-child usage channel).
  ///
  /// The snapshot is taken UNDER the lock (the counters and the resolved
  /// window are consistent) and the sink is called AFTER the lock is
  /// released — a callback under `mutex_` would deadlock.
  ///
  /// The window is read as the member `config_.maxContextTokens` INSIDE the
  /// lock scope — NOT through `getMaxContextTokens()` (that accessor takes
  /// `mutex_` itself and `std::mutex` is not recursive).
  void publishUsage_();

  // The compaction trigger's occupancy floor for this session: the
  // provider's measured prompt count + the rows appended since the
  // measurement's anchor (see measuredOccupancy()). -1 = no usable
  // measurement (the caller falls back to the chars/4 estimate alone).
  // Thread-safe: takes mutex_ internally; call it WITHOUT mutex_ held.
  long long measuredOccupancyFloor(
      const std::vector<nexus::CompactionMsg>& history) const;

  // Key pool for 429 rotation. Built in init() from config_.apiKey plus any
  // config_.apiKeys; refreshed atomically by add/remove helpers.
  ApiKeyRotator keyRotator_;

  // Rebuild keyRotator_ from config_.apiKey + config_.apiKeys (de-duped,
  // blanks dropped, active key first). Caller holds mutex_.
  void rebuildKeyPool();

  // Shared helper: one-shot raw LLM call over a provider pool. `altRotator`
  // — when set, the call runs on THAT pool (the role-dispatched pool: the
  // bot's generateDistill hands performWithRotation a role-filtered rotator
  // and the global one stays untouched). Null = the general chat pool.
  std::string doRawGenerate(const std::string& prompt,
                            const std::string& systemPrompt = std::string(),
                            const ApiKeyRotator* altRotator = nullptr);

  // Perform one HTTP request through the rotator-driven 429/5xx retry
  // policy. Takes the request *ingredients* (messages, tools,
  // responseFormat, sendToolChoice): on each attempt it asks the rotator for
  // the current Provider, calls buildRequestBody() to shape the per-provider
  // JSON body (top_k, max_tokens_param, response_format toggle, …), sets
  // CURLOPT_URL + Authorization from that provider, and issues the request.
  // On a 200 it advances the rotator, so the next request round-robins to
  // the next provider — free load balancing across non-429ing providers.
  //
  // `sendToolChoice`: true -> "auto", false -> "none". Pass true for the
  // initial request; false for nudges/retries where we want a plain text
  // reply, not another tool call.
  //
  // NOTE: must be called WITHOUT mutex_ held (it invokes curl_easy_perform,
  // which can block on network).
  //
  // `stream` — the request streams via SSE when the per-attempt provider
  // allows it (provider.sendStream). The SSE body is folded into a
  // synthesized non-streaming chat-completion body so the parse/nudge/tool-
  // loop paths are unchanged; each delta additionally reaches streamSink_.
  struct RetryResult {
    CURLcode curlRes = CURLE_OK;
    long httpCode = 0;
    std::string body;
    /// True when the SERVING attempt shipped native OpenAI tools (the
    /// provider opted in AND a tools array was built). The caller uses it to
    /// interpret the reply shape: native replies are PROSE + server-structured
    /// tool_calls — the manual-mode strict-envelope contract does not apply.
    bool nativeToolsShipped = false;
  };
  RetryResult performWithRotation(CURL* curl,
                                  const rapidjson::Value& messages,
                                  const rapidjson::Value& tools,
                                  const rapidjson::Value& responseFormat,
                                  bool sendToolChoice,
                                  bool stream = false,
                                  const ApiKeyRotator* altRotator = nullptr);

  // === Async multi-handle state machine ==============================
  //
  // One InflightRequest per concurrent PromptRequest, held in a
  // std::list<InflightRequest> and driven via stepInflight() on every
  // curl_multi_info_read completion. Lifetime: created when a PromptRequest
  // is dequeued from the mailbox, destroyed when phase reaches Done. The
  // CURL* easy handle is owned by the InflightRequest (curl_easy_init at
  // construction, curl_easy_cleanup at destruction); the multi handle
  // (CURLM*) is owned by the loop, not by the InflightRequest.
public:
  enum class InflightPhase {
    BuildingBody,         // initial entry; about to construct first HTTP attempt
    AwaitingProvider,     // every provider in the pool is HELD by a live
                           // worker — the request WAITS for a release (the
                           // pool is the concurrency bound)
    InflightHTTP,         // curl_easy added to multi, awaiting completion
    ParsingReply,         // got a 200; parsing envelope + deciding next move
    ToolCallPending,      // model returned tool_calls; will re-arm with tools results
    NudgePending,         // malformed envelope; will re-arm with nudge message (1x only)
    AwaitingRetryBackoff, // 429/5xx; sleeping until retryReadyAt
    Done                  // final reply emitted (or fatal error); cleanup next
  };

private:

  struct InflightRequest {
    /// Out-of-line dtor + move: the inflight_ list member makes
    /// ~InflightRequest odr-reachable from every TU — unique_ptr<SseState>'s
    /// dtor must stay .cpp-only (SseState is opaque).
    InflightRequest() = default;
    ~InflightRequest();
    InflightRequest(InflightRequest&&) noexcept;

    std::string prompt;      // the original PromptRequest, captured by value
    std::string fullPrompt;  // after memory recall + skill-state injection

    CURL* easy = nullptr;    // owned: init/cleanup tied to this struct's lifetime
    CURLM* multi = nullptr;  // borrowed from the loop — never init/cleanup here

    // Per-attempt HTTP response accumulators. Reset on each re-arm.
    std::string responseBody;
    // The 429/5xx-relevant response headers of THIS attempt (the curl
    // header callback fills both — Retry-After AND X-RateLimit-Reset; the
    // OpenRouter finding, 2026-12-22).
    nexus::RetryHeaderCapture retryHeaders;
    long lastHttpCode = 0;
    CURLcode lastCurlRes = CURLE_OK;

    // Monotonic per processAsyncBatch call: tells concurrent requests apart
    // in the dispatch-loop log lines.
    uint64_t reqId = 0;

    // The newest history row id this request SHIPPED — the anchor for the
    // provider's measured prompt count, so the next turn's compaction floor =
    // that count + the rows appended since. -1 = no history (unusable).
    long long promptAnchorRowId = -1;

    // The current tool round's event seqs (the assistant's reply + the last
    // tool result). The round's messages name them, so the id mapping stays
    // index-aligned with `messages`.
    long long roundAssistantSeq = 0;
    long long roundResultsSeq = 0;

    // Per-attempt header list anchor. The setopts live on the easy handle
    // (CURLOPT_HTTPHEADER), but the slist memory is ours — curl borrows the
    // pointer until the request is sent. The post-I/O cleanup path frees it
    // (curl_slist_free_all) and resets CURLOPT_HTTPHEADER to nullptr.
    struct curl_slist* attemptHeaders = nullptr;

    // Per-attempt serialized request body. Kept on the request so curl's
    // CURLOPT_POSTFIELDS pointer stays valid for the in-flight transfer (the
    // body must outlive buildAndStartAttempt in the async path).
    std::string requestBody;

    // Per-attempt User-Agent. Owned by the request for the same reason as
    // requestBody: the CURLOPT_USERAGENT pointer must stay valid for the
    // in-flight transfer. Empty = the built-in default.
    std::string attemptUserAgent;

    // Per-request rotation state. Each request has its OWN ApiKeyRotator,
    // isolated from other in-flight requests' retry state. The global
    // keyRotator_ is only bumped (advanceForNextRequest) on success — no
    // mutex held during HTTP flights.
    //
    // INLINE STORAGE IS INTENTIONALLY AVOIDED: ApiKeyRotator owns a mutable
    // std::mutex, and std::mutex is neither copyable nor movable. A
    // unique_ptr defers the mutex-stays-put invariant to heap storage.
    std::unique_ptr<ApiKeyRotator> perRequestRotator;

    // THE HELD PROVIDER (the operator's rule, 2026-12-17): the index of the
    // pool provider this request currently holds (kNoProvider = it holds
    // none). The hold lasts while the request is ON THE WIRE ✓ — two
    // concurrent workers never share a provider ✓ (the live evidence: eight
    // parallel children over a four-provider pool → "all providers
    // exhausted" ✓). The hold is released when the request leaves the wire
    // (the tool round, the nudge, the backoff, the terminal reply ✓).
    std::size_t heldProviderIndex = ApiKeyRotator::kNoProvider;

    // Envelope + tool-call state. messages grows across iterations as tool
    // results are appended; one request may drive multiple easy cycles.
    rapidjson::Document messages;
    // The durable row id of each message, index-aligned with `messages`: 0 =
    // "not a database row" (the system message, the checkpoint summary, the
    // length-continue's echo + nudge). The checkpoint's covers_id is the last
    // NON-ZERO id of the span it shadows — a real row, never a guess.
    std::vector<long long> msgRowIds;
    // The index of the checkpoint's summary message inside `messages` (1 when
    // a checkpoint is in the shape, -1 when there is none). The summary is
    // NOT part of the conversation the gate summarizes: it reaches the
    // summarizer as the consolidating update's `prev`.
    int checkpointMsgIndex = -1;
    // The compaction attempts this turn has spent (the request object lives
    // for the whole turn): a refused or failed compaction must not cost a
    // blocking summarizer round-trip on EVERY request of the turn.
    int compactionAttempts = 0;
    long long turnId = 0;            // the turn's ordinal in the log
    rapidjson::Document responseFormatSnap;  // snapshot taken at request entry
    // build_request_body.h keeps `tools` + `sendToolChoice` on its signature
    // for caller API stability but ignores both under the manual tool-call
    // design. We carry them so buildAndStartAttempt can mirror
    // performWithRotation's args exactly.
    rapidjson::Document tools;
    bool sendToolChoice = true;
    int iteration = 0;  // 1..the configured cap; cap+1 is the trip-wire
                        // round that DETECTS the cap (0 = unbounded)
    /// THE FINAL STEP (2026-12-12, opencode's max-steps contract): the turn
    /// hit the tool-iteration cap, so the tools are DISABLED for this
    /// request — the body ships no catalog and no tool_choice — and the
    /// model MUST answer with text only (the max-steps instruction rides
    /// the request's messages). Set once per turn; never cleared.
    bool finalStepNoTools = false;
    // The salvage-once guard for 400 context-length overflows: the
    // deterministic pruner runs once; a second 400 → hard bail.
    bool recoveredFromContextOverflow = false;
    // Transient-transport retry budget: a dead keepalive or a refused/reset
    // connection must rotate to the next provider instead of surfacing
    // "CURL error" in the TUI — same policy as 429/5xx, bounded so a truly
    // dead pool still fails honestly.
    int transportRetries = 0;

    // THE REPEAT GUARD ✓ — the per-turn advisory chain over the tool loop's
    // calls ✓ (the seam: core/repeat_guard.h ✓). A new request is a fresh
    // chain ✓; an operator steer mid-turn resets it ✓.
    RepeatGuard repeatGuard;

    // === Per-request snapshots ====================================
    // The synchronous path reads config_, currentSessionId_ and currentUser_
    // off the LlamaClient globals; under N=4 concurrency each in-flight
    // request would otherwise see whichever request was dequeued last. We
    // freeze a snapshot at drain-time so the request reads ONLY off `req.*`.
    // The snapshots are taken under mutex_ at drain-time, before the easy
    // handle is ever added to multi; stepInflight and emitReplyAndLog never
    // touch the LlamaClient globals directly — always `req.*Snap`.
    LlamaConfig cfgSnap;
    std::string systemPromptSnap;
    std::string sessionIdSnap;  // currentSessionId_ at drain time

    // === SSE streaming wiring ==============================================
    // buildAndStartAttempt swaps WriteCallback for SseWriteCallback iff
    // (streamRequest && provider.sendStream && sseState != nullptr). The
    // state object is OWNED by the request via sseOwner (InflightRequests live
    // in std::list — address-stable); sseState points at the owned object (or
    // stays null when streaming is off entirely). The sink binding points at
    // streamSinkSnap — a per-request copy of the StreamSink, snapshotted at
    // drain time like the other *Snap fields so a UI re-wire mid-flight
    // can't flap the delta feed.
    std::unique_ptr<SseState> sseOwner;
    SseState* sseState = nullptr;  // == sseOwner.get() when streaming
    bool streamRequest = false;
    StreamSink streamSinkSnap;
    // One-shot latch: after a failed SSE attempt for THIS request we retry
    // once in plain mode and then keep plain for the rest of the request (the
    // sync path re-streams every iteration).
    bool sseFallbackDone = false;

    // === Per-iteration envelope state (the coroutine's locals) ===========
    // The synchronous path held these in function-local variables across the
    // multi-turn tool-call loop. The coroutine requires them to persist
    // across dispatch-loop strides, so they live on the InflightRequest.
    //
    // `content`: the in-progress envelope string from the latest HTTP
    //   completion. Set by ParsingReply; consumed by ToolCallPending (the
    //   assistant echo), NudgePending (the nudge trigger), and Done (it
    //   becomes finalContent once validated).
    std::string content;
    // finish_reason=="length" auto-continuation (bounded): raw partial text
    // accumulates across continuation requests; when the model stops, content
    // = parts + final slice, THEN envelope-validated as a whole (the cut may
    // be mid-JSON — concatenation heals it).
    std::string continuationParts;
    int continuationCount = 0;
    // `firstTurnRaw`: the ORIGINAL model output on the final-reply turn,
    //   captured BEFORE any nudge mutate the conversation. The synth
    //   fallback's WARN log correlates "model honored response_format
    //   originally, nudge re-broke it" vs "model has NEVER honored
    //   response_format".
    std::string firstTurnRaw;
    // `nudgeCount`: 0..maxRetries(=2). Incremented on each nudge attempt;
    //   bounded so a chatty-non-compliant model can't loop forever.
    int nudgeCount = 0;

    bool nudged = false;       // set on first nudge; never re-nudge
    nexus::AssistantReply reply;  // the CURRENT round's parsed reply
    nexus::AssistantReply finalReply;  // the terminal reply (phase == Done)
    bool finalOk = true;          // false = a terminal error (see the sites)
    bool external = false;     // P3: begun via beginTurn (the result is
                               // captured into externalResult_ at Done)

    // Back-compat flag: kept so emitReplyAndLog can skip ctxManager row
    // writes (the synchronous path logs them inline). It stays false;
    // emitReplyAndLog writes the rows. See the emitReplyAndLog impl for the
    // dual-write avoidance contract.
    bool skipLLMInternalLog = false;

    // Retry scheduling. Set when a 429/5xx decides to wait before the next
    // attempt; the loop polls steady_clock and re-arms when
    // retryReadyAt <= now.
    std::chrono::steady_clock::time_point retryReadyAt{};

    // Per-request step counter for the 429-pool-exhausted fallback path
    // (AwaitingRetryBackoff entries where the origin sent NO Retry-After).
    // Each entry with no hint calls backoffFor429(count++), producing 1s,
    // 2s, 4s, 8s, 16s, 30s-cap with ±20% jitter — so a request that 429s
    // through multiple cooldowns waits progressively longer, and concurrent
    // requests that 429 together wake at distinct jittered offsets. It is
    // per-request (not per-rotator), so each new InflightRequest starts at
    // step 0.
    std::size_t rateLimitedAttempts = 0;

    // THE 429/5xx RETRY BUDGET. The async engine has no retry driver above
    // it: without this budget a rate-limited request is parked on backoff
    // and retried FOREVER. ATTEMPTS-ONLY since 2026-12-21 (the operator's
    // ruling: a stepped backoff retry is not a hard limit — the original
    // 300 s wall clock counted each attempt's WIRE TIME and abandoned a
    // live retry after two ~5-minute 504s). The counter backstops a fast
    // origin that can spin the pool; exhaustion ships an honest error
    // envelope — after the error-close steer drain (never an unconsumed
    // steer). Guarded by http_retry.h's asyncRetryBudgetExhausted, the
    // single source of truth for the limit.
    int retryableResponses = 0;

    // Zombie-stream rotations used (LOW_SPEED abort recovery): caps the
    // mid-stream-stall rotation at exactly ONE fresh provider, so a provider
    // whose LB reliably idle-kills long streams can't bounce the request
    // around the pool forever. Second stall → generic error path.
    int sseZombieRotations = 0;

    InflightPhase phase = InflightPhase::BuildingBody;
  };

  std::list<InflightRequest> inflight_;  // shared by the mailbox loop + the external drive path

  // 400-overflow salvage: rebuild req.messages with pruned tool payloads —
  // deterministic (no LLM call) and one-shot per request. Returns false when
  // the request has already had its one salvage attempt.
  bool salvageFromContextOverflow(InflightRequest& req);

  /// THE COMPACTION GATE (opencode's shape): the compaction runs BEFORE
  /// every request that ships a prompt — the first request of a turn, every
  /// tool round, every length-continue — not once per turn.
  ///
  /// The conversation is the request's own `messages` array (what the model
  /// sees), with `msgRowIds` mapping each message back to its durable row.
  /// When the gate fires it summarizes the oldest span, records the
  /// checkpoint (covers_id = the last REAL row of that span) and rebuilds
  /// the shape as [system][the summary][the token-priced tail]. Worker-thread
  /// only; returns true when the request's shape changed.
  bool compactIfNeeded(InflightRequest& req);

 public:
  /// THE FORCED COMPACTION (the /compact verb): the same fold-based
  /// compaction — the ceiling check is BYPASSED (the operator pays the
  /// round-trip on purpose).
  ///
  /// ONE implementation: the verb and the request-build gate share the core.
  /// Returns false when there was nothing to compact.
  ///
  /// Worker-thread only (the summarizer is a nested LLM round-trip).
  bool compactNow(const std::string& sessionId);

 private:
  /// The compaction core (the fold + the span + the summarizer + the bracket
  /// bookkeeping).
  bool compactSurface(const std::string& sessionId, long long window,
                      int& attempts, long long compactionId, bool force);

  /**
   * Append one typed event to a session's log.
   *
   * The session is the REQUEST's snapshot, not the client's current one: the
   * operator can switch sessions while a turn is in flight, and the in-flight
   * turn's events belong to the session that started it.
   *
   * The payload's `surfaceOp` goes FIRST for the surface events — the fold
   * reads it with a scanner that takes the first match (so a match inside the
   * content can never shadow the real one).
   *
   * Returns the event's seq (0 = the write failed) — the log's id space.
   *
   * No-op without a context manager or without a session.
   */
  long long appendEvent(const std::string& sessionId, const std::string& type,
                        const std::string& dataJson);

  /// The surface event's payload: the surfaceOp first, then the body. The op
  /// goes FIRST — the fold scans for the first match, and the writer
  /// preserves insertion order, so the body's own key can never shadow it.
  static std::string surfacePayload(const rapidjson::Value& body);

  /// The turn's ordinal in the log (the turn id every event carries).
  long long nextTurnId() { return ++turnCounter_; }

  std::atomic<long long> turnCounter_{0};

  /// Step the state machine for one InflightRequest. Called by
  /// processAsyncBatch on every curl_multi_info_read completion AND when
  /// retryReadyAt has elapsed. Returns true when the request should be
  /// re-added to `multi`; false when it is Done (the loop cleans it up).
  bool stepInflight(InflightRequest& req);

  /// The BuildingBody phase: assemble the request's body (the system prompt,
  /// the history shape, the tool catalog) and arm the next HTTP attempt on
  /// a HELD provider. FIRST ENTRY, or re-entry after a tool round, a nudge, a
  /// steer drain, or the one-shot SSE plain-mode fallback.
  ///
  /// Returns true when the easy handle must be re-added to `multi`; false
  /// parks the request for the dispatch loop's next kick (or ends the turn).
  bool stepBuildingBody(InflightRequest& req);

  /// Arm the next HTTP attempt on a HELD provider (the reservation ✓).
  ///
  /// THE RESERVATION (the operator's rule, 2026-12-17): the request takes a
  /// FREE provider from the pool's PROCESS-WIDE lease and holds it while it
  /// is on the wire ✓ — the next worker never gets the same provider ✓.
  /// When every provider is held, the request parks at `AwaitingProvider`
  /// and waits for a release (the pool is the concurrency bound ✓).
  ///
  /// @param preferred the provider the caller insists on (the rotated one
  ///        after a 429) — kNoProvider lets the pool's hand-out cursor
  ///        choose (the process-wide round-robin ✓).
  ///
  /// Returns true when the easy handle must be re-added to `multi`; false
  /// when the request parked (AwaitingProvider) or ended.
  bool armAttempt(InflightRequest& req,
                   std::size_t preferred = ApiKeyRotator::kNoProvider);

  /// Release the provider this request holds (it left the wire ✓).
  void releaseHeldProvider(InflightRequest& req);

  /// The InflightHTTP phase: an HTTP flight just completed. Interpret the
  /// result — the transport failures, the 429/5xx backoff, the one-shot
  /// context-overflow salvage, the SSE fold, and the cancel path.
  ///
  /// Returns true when the easy handle must be re-added to `multi`; false
  /// parks the request for the dispatch loop's next kick (or ends the turn).
  bool stepInflightHttp(InflightRequest& req);

  /// The ParsingReply phase: interpret the just-completed HTTP body — the
  /// assistant's content, the native-vs-manual transport split, the
  /// tool-call branch and the nudge branch.
  ///
  /// Returns true when the easy handle must be re-added to `multi`; false
  /// parks the request for the dispatch loop's next kick (or ends the turn).
  bool stepParsingReply(InflightRequest& req);

  /// The ToolCallPending phase: execute tool_calls[] from the last reply and
  /// append the assistant echo + the tool results to the request's messages.
  ///
  /// Returns true when the easy handle must be re-added to `multi`; false
  /// parks the request for the dispatch loop's next kick (or ends the turn).
  bool stepToolCallPending(InflightRequest& req);

  /// The NudgePending phase: the model's reply did not honor the transport's
  /// contract. Re-prompt with a correction nudge (bounded), or synthesize the
  /// fallback envelope once the nudge budget is spent.
  ///
  /// Returns true when the easy handle must be re-added to `multi`; false
  /// parks the request for the dispatch loop's next kick (or ends the turn).
  bool stepNudgePending(InflightRequest& req);

  /// The AwaitingRetryBackoff phase: the dispatch loop saw retryReadyAt
  /// elapsed. Re-arm a fresh HTTP attempt on the new (rotated) provider.
  ///
  /// Returns true when the easy handle must be re-added to `multi`.
  bool stepAwaitingRetryBackoff(InflightRequest& req);

  /// Drain the queued steers into `msgs` (the request's message array).
  ///
  /// Each steered line becomes a user-role message on `msgs` AND is recorded
  /// in the typed log; the InfoSink echo tells the UI it landed. `ids` (when
  /// given) rides along so the request's row-id mapping stays aligned with
  /// the messages array. THE COALESCING: CONSECUTIVE OPERATOR steers become
  /// ONE user message (the texts joined by "\n\n"); a NOTICE (a settle
  /// notice) stays its own developer message and BREAKS the operator run.
  ///
  /// Returns the number of groups appended. Worker-thread only.
  /// THE ERROR-CLOSE STEER DRAIN: called at a turn-ending ERROR close
  /// right before the honest envelope. When a steer is pending, the error
  /// becomes the assistant echo in the context, the pending steers become
  /// the next user messages (persisted + UI-echoed by drainSteers), and
  /// the request re-arms ONCE (BuildingBody) — the turn stays open and the
  /// model answers the steer. @return true when the turn was kept open
  /// (the caller returns immediately; the BuildingBody kick re-drives).
  /// Worker-thread only (the dispatch loop's close paths).
  bool keepOpenForSteers(InflightRequest& req, const std::string& errorText);

  int drainSteers(InflightRequest& req, rapidjson::Document& msgs,
                  std::vector<long long>* ids, long long* anchor);

  // Build the per-attempt curl_easy_setopt chain for one HTTP attempt
  // against `provider`: URL, headers, POSTFIELDS, WRITEDATA, HEADERDATA and
  // the static setopts (all idempotent — safe to re-set per attempt). Does
  // NOT call curl_easy_perform and does NOT add the easy handle to any
  // multi; the caller owns the I/O dispatch. The request body is stashed on
  // `req.requestBody` so curl's POSTFIELDS pointer stays valid for the
  // in-flight transfer.
  std::string buildAndStartAttempt(InflightRequest& req,
                                   const Provider& provider);

  // Emit the final reply (via a caller-supplied callback) + log the assistant
  // row to ContextManager. Called by stepInflight on the Done transition.
  // The callback indirection keeps llama_client decoupled from the
  // reply-sink implementation.
  void emitReplyAndLog(InflightRequest& req,
                       std::function<void(const std::string& message)> emit);
};

} // namespace nexus

#endif

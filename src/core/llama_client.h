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
#include <json/json.h>
#include <curl/curl.h>
#include <poll.h>
#include "context_manager.h"
#include "context_compaction.h"
#include "tools/tool_manager.h"
#include "llm_rate_limiter.h"
#include "api_key_rotator.h"
#include "provider.h"
#include "messagequeue.hpp"  // concurrency::Tid, MessageQueue<PromptRequest>

namespace nexus {

// Forward declaration so processAsyncBatch's mailbox abstraction can name it
// in its signature without pulling agent.h into every TU that includes
// llama_client.h. Full definition lives in prompt_request.h as struct
// PromptRequest.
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
  /// Rotation-wide default for Provider::catalogProvider (a provider block
  /// overrides): the models.dev provider id this pool serves.
  std::string catalogProvider;
  // double, not float — see Provider's comment: floats widen to ugly
  // decimal artifacts ("0.949999988079071") that upstreams reject.
  double temperature = 0.2;
  double topP = 0.7;
  int topK = 20;
  int maxTokens = 8192;
  double presencePenalty = 0.0;
  double frequencyPenalty = 0.0;
  double repetitionPenalty = 1.0;
  int seed = -1;                     // -1 = let server pick (only sent when sendSeed=true)
  // The context window IS the model's context length, in TOKENS — there is
  // no message-count knob (the qt-irc-test "context_window" was removed).
  // 0 = UNRESOLVED: populated at init/setModel time from the model catalog
  // (model_catalog.h) — the model is authoritative. An explicit
  // `inference.max_context_tokens` config value (see maxContextTokensSet)
  // is the only override and exists for models the catalog doesn't know.
  // With 0/unresolved, history is shipped as fetched with NO trimming and
  // NO compaction; an Info note tells the operator to set the knob.
  long long maxContextTokens = 0;
  // true iff the operator set inference.max_context_tokens explicitly —
  // catalog resolution still wins for a known model, but this flags that an
  // override exists to fall back on for unknown models (no silent defaults).
  bool maxContextTokensSet = false;
  // The free buffer below the model's limit: the compaction fires when the
  // context crosses (window - buffer) — opencode's shape (2026-11-11).
  // 0 (the default) means "unset": the buffer is 15% of the window, or
  // 16000 tokens when the window is at least twice that (see
  // context_compaction.h's compactionCeiling). The operator overrides it
  // with `inference.compaction_buffer_tokens`; there is deliberately NO
  // reserved-output subtraction any more — it fired at 68.75% of a 262144
  // window and, with a large output budget, would have halved the usable
  // window.
  long long reservedContextTokens = 0;
  // The memory CAPTURE (the 2026-11-16 memory system redesign, phase 4 ✓):
  // the distiller thread that turns the finished turns into durable memory
  // records ✓. ON by default ✓ (the spec ✓) — the operator turns it OFF
  // with `inference.memory_capture: false` ✓ when the extra LLM call is
  // not wanted ✓ (the capture's trigger is ≥5K tokens of growth AND 3 tool
  // calls ✓ — see memory_capture.h ✓).
  bool memoryCapture = true;
  // Stream the main tool-loop requests over SSE (deltas → the UI's live
  // thinking/reply blocks). Requests carry stream:true ONLY when this is set
  // — operators opt in per config (`inference.stream`), so providers without
  // SSE support get plain completions. The per-provider `sendStream` knob
  // still applies as a capability gate (either false ⇒ non-streaming).
  // Nudge/compaction calls always stay non-streaming.
  bool stream = false;
  // Carrier for provider-block send_stream inheritance: mirrors `stream`
  // at parse time (config.cpp applyInference), so `stream: true` makes
  // every provider in the rotation stream unless it explicitly opts out
  // with its own send_stream:false. Kept separate from `stream` — this is
  // the per-PROVIDER default, that is the per-REQUEST want.
  bool sendStream = false;
  // Reasoning knobs, rotation-wide defaults: `inference.reasoning_effort` /
  // `inference.reasoning_budget_tokens` / `inference.reasoning_budget_param` /
  // `inference.send_reasoning_budget` set them once for every provider;
  // per-provider blocks override. applyProviderBlock inherits from these.
  // (The Provider struct docs the wire semantics — the budget's wire PATH is
  // per-model, and the gate keeps it off models that lack the field.)
  std::string reasoningEffort;
  long long reasoningBudgetTokens = 0;
  std::string reasoningBudgetParam;  // "" = no resolvable path, don't send
  bool sendReasoningBudget = false;
  // GLM clear_thinking (rotation-wide default; per-provider overrides):
  // ships chat_template_kwargs.clear_thinking=true for chat scenarios.
  // The send_* gate defaults FALSE (operator ruling 2026-10-30): the flag
  // is GLM-specific, so it is opt-in, never rotation-wide by accident.
  bool clearThinking = false;
  bool sendClearThinking = false;
  // Silent-stream stall budget, SECONDS (rotation-wide default; per-provider
  // overrides). Drives BOTH zombie guards: curl LOW_SPEED_TIME and the
  // appdata (no-visible-delta) clock. Provider.stallTimeoutS docs the live
  // NIM TTFB case; 60s stays the default for fast endpoints.
  int stallTimeoutS = 60;
  // Native OpenAI tool calling (industry standard), rotation-wide default.
  // true = ship the `tools` array + `tool_choice` and DROP the strict-
  // envelope response_format: the server structures tool_calls and the
  // reply is prose. Per-provider blocks override (the send_stream idiom).
  bool sendNativeTools = false;
  };

class LlamaClient {
public:
  /// Out-of-line (P3): the inflight_ list member would otherwise force
  /// ~InflightRequest — and unique_ptr<SseState>'s dtor — into every TU
  /// that includes this header, but SseState is deliberately .cpp-opaque.
  ~LlamaClient();
  bool init(const LlamaConfig& config);
  // Raw one-shot LLM call through the main provider pool. Bypasses the
  // strict-envelope builder + tool-call loop, ships no response_format, and
  // returns the raw assistant content. Used by context compaction to produce
  // a plain-prose summary of overflowing history. Reuses performWithRotation
  // so 429/5xx + provider rotation apply. Kept off the async engine path.
  //
  // THE SYSTEM PROMPT IS THE CALLER'S ✓ (2026-11-18 ✓ — the live run ✓):
  // the default is the compaction's neutral "plain prose, no JSON" prompt ✓
  // — but a caller with a DIFFERENT contract ✓ (the memory distiller ✓ —
  // its JSON array ✓) MUST pass its own ✓: the system prompt outranks the
  // user message ✓, so the shared default made the distiller answer with
  // prose ✓ and the schema gate dropped the span ✓ (the live NIM run ✓ —
  // a false green against the fake server ✓, which ignores the system
  // prompt ✓). An empty `systemPrompt` keeps the default ✓.
  //
  // THE ROLE ✓ (2026-11-18 ✓ — the live distiller ✓): a non-empty `role`
  // dispatches the call to the providers RESERVED for that role ✓ (the
  // qt-irc-test port ✓ — the bot's clients.json provider blocks carry a
  // `role` tag ✓) instead of the general chat pool ✓. The memory distiller
  // asks for "distill" ✓ — the operator dedicates a fast, thinking-off
  // endpoint to it there ✓ (live: the general pool's `reasoning_effort:
  // "max"` made the distiller reason for MINUTES ✓ and the 300s raw-call
  // budget expired before the first token ✓). A role with NO provider is an
  // HONEST error ✓ — the call never silently borrows the chat rotation ✓.
  std::string generateRaw(const std::string& prompt,
                          const std::string& systemPrompt = std::string(),
                          const std::string& role = std::string());

  void setSessionId(const std::string& sessionId) { currentSessionId_ = sessionId; }
  void setContextManager(std::shared_ptr<ContextManager> mgr) { ctxManager_ = mgr; }
  void setToolManager(std::shared_ptr<ToolManager> toolManager);

  /// THE MEMORY-BLOCK INJECTION (2026-11-19 — the single child path): on
  /// by default ✓ (a session's context carries the operator's facts ✓ + the
  /// learned records ✓). A SUBAGENT CHILD turns it OFF ✓ — the child's
  /// context is the SEED + the task ✓ (the spec §6 ✓): the seed already
  /// selects the same learned records ✓, so a second copy would duplicate
  /// them ✓ and spend the child's window ✓.
  ///
  /// A structured flag ✓ — no session-name heuristic ✓, no DB lookup ✓.
  ///
  /// THREAD-SAFETY: worker-thread-only ✓ — set it on the SAME worker that
  /// runs the turn ✓ (the tools run there ✓ — the child's client is
  /// configured there ✓) and BEFORE the turn begins ✓ (the request build
  /// reads it ✓ — once per request ✓). It is a plain flag, NOT atomic ✓:
  /// a cross-thread write would be a data race ✓ — make it atomic if
  /// another writer ever appears ✓.
  void setMemoryInjection(bool enabled) { memoryInjection_ = enabled; }
  bool memoryInjectionEnabled() const { return memoryInjection_; }

  /// P3: same-round subagent GROUPING. When one envelope carries >= 2
  /// subagent tool_calls, the engine executes them via ONE
  /// SubagentRunner::runParallel (union pump, waves) instead of the
  /// per-call plugin path; a single subagent call keeps the plugin path
  /// (spec parity). Non-owning: the Agent owns the runner; must outlive
  /// the engine's inflight turns.
  void setSubagentRunner(SubagentRunner* r) { subagentRunner_ = r; }
  void reloadTools();
  void setSystemPrompt(const std::string& prompt);

  // Mutex-guarded copy of the CURRENT composed system prompt (skills
  // catalog + session memories included). The subagent runner seeds the
  // child LlamaClient with this — fork children inherit context.
  std::string currentSystemPrompt() const;
  std::string getSystemPrompt() const;
  bool loadSchema(const std::string& schemaPath);
  void applySchema(const std::string& schemaName);
  void clearSchema();
  std::string listSchemas() const;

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
  // Interrupt a running generate() (called from a UI keypress thread — sets
  // the cancel flag; the in-flight curl progress callback sees it on its next
  // dispatcher tick and aborts the transfer cleanly).
  std::atomic<bool> cancelRequested_{false};
  void cancelCurrent() { cancelRequested_.store(true); }
  void resetCancel() { cancelRequested_.store(false); }
  bool isCancelRequested() const { return cancelRequested_.load(); }

  // === Steer (operator mid-turn injection) ===================================
  // Ctrl+S while a turn is running (kimi-code `steer`): text lands in this
  // queue and the generate() tool loop appends each entry as a user-role
  // message at the NEXT STEP BOUNDARY — i.e. after the results of the tool
  // batch that just finished, before the next request is built. A steer
  // arriving while the model is mid-stream with no pending tools waits in
  // the queue; if the turn finishes without consuming it, the NEXT generate()
  // drains it at its first step boundary, which makes it behave just like a
  // queued prompt.
  //
  // Steer semantics (2026-09-22, opencode/ZCode/kimi verified): QUEUE ONLY.
  // Submit-during-stream NEVER aborts the in-flight request (the mid-word
  // cut + raw-partial echo corrupted turns); the current stream runs to
  // completion and the steer lands as a normal user message at the NEXT
  // REQUEST BOUNDARY — drained in ToolCallPending (after tool results)
  // and at turn close (ParsingReply keeps the turn open while steers
  // are pending).
  void steer(const std::string& text);
  /// Steer an ENVIRONMENT notice (a settle notice ✓): it rides as a
  /// developer message in the typed log (the environment speaking, not the
  /// operator ✓) and as a user message in the request (the providers'
  /// role mapping is a per-provider knob ✓).
  void steerNotice(const std::string& text);
  /// Steer an ENVIRONMENT notice with a UI LABEL — the one line the
  /// transcript shows for it (e.g. "background job shell-1 — delivered to
  /// the turn"). The label is DISPLAY ONLY: the model receives the notice
  /// text ✓. Without a label the notice echoes as "background job
  /// completed" ✓.
  void steerNotice(const std::string& text, const std::string& label);
  void steer(const std::string& text, bool notice);
  void steer(const std::string& text, bool notice, const std::string& label);
  size_t steerPending() const;
  // Appdata watchdog (2026-09-27, the 08:20 kimi-k3 stall): keepalive
  // bytes defeat the LOW_SPEED guard; the implementation lives in
  // llama_client.cpp as TU-scope functions (worker-thread-only) armed on
  // streaming attempts — see the write-up there.

  // Live HTTP flights in the multi engine (maintained by processAsyncBatch).
  // steer() only aborts when this is > 0 — otherwise its abort flags would
  // latch with no completion to consume them (hot re-arm loop at idle).
  std::atomic<size_t> inFlightCount_{0};

  // === Streaming sink (SSE) ====================================================  // When a request streams (provider sendStream + call asks for it), each
  // reasoning delta and envelope-content delta arrives here LIVE, on the
  // generate() (worker) thread, as it lands from the wire. UI marshals via
  // App::post. Empty hooks = no per-delta delivery (accumulation still runs).
  struct StreamSink {
    std::function<void(const std::string&)> onReasoning;  // delta.reasoning_content
    std::function<void(const std::string&)> onText;       // delta.content
  };
  void setStreamSink(StreamSink sink);
  StreamSink streamSinkSnapshot() const;

  // Tool-activity sink: one STRUCTURED event per tool-call start/finish,
  // emitted from inside the tool-call loop on the generate()/worker thread.
  // The UI renders these as gutter-bullet transcript rows (claudex pattern):
  // start  → "● name(args-preview)" with a pending dot; finish recolors the
  // dot green/red and adds the indented "  ⎿  result" row. Never free-form
  // text — formatting is the UI's job, payload is the core's.
  struct ToolEvent {
    bool start = true;             // true = call about to run, false = done
    std::string name;              // tool name ("read_file", "shell", ...)
    // start only: compact JSON of the args (up to ~64KiB; enough for the UI
    // to format a per-tool marquee). May be cut mid-JSON, so UI must fall
    // back to a raw capped dump if it doesn't parse.
    std::string argPreview;
    // finish only: raw result string, truncated at ~8KiB.
    std::string resultPreview;
    std::size_t resultBytes = 0;   // finish only: full result size
    int resultMoreLines = 0;       // finish only: lines past the truncation
    bool isError = false;          // finish only: result begins with "Error:"
    /// finish only: the BACKGROUND JOB's id when the tool launched one
    /// ("shell-1" ✓) — read from the tool's STRUCTURED result envelope
    /// ({"background":true,"job_id":"shell-1"} ✓), NEVER by matching text
    /// ✓. The UI ties the launch row to the job by this id ✓ (the settle
    /// event carries the same id ✓).
    std::string jobId;
    /// The NATIVE tool-call id (the provider's own call id ✓ — empty when
    /// the provider sent none ✓). The UI pairs a result row with ITS OWN
    /// call row through this id ✓ — never by matching prose ✓ (two
    /// same-round calls must not share a result row ✓ — the 2026-11-22
    /// bundle, Task 4 ✓).
    std::string callId;
  };
  using ToolEventSink = std::function<void(const ToolEvent&)>;
  void setToolEventSink(ToolEventSink sink);
  ToolEventSink toolEventSinkSnapshot() const;

  // Operator-visible status notes that happen INSIDE the engine and merit
  // UI feedback (automatic context compaction firing, unresolved context
  // windows, …). Forwarded to the transcript as dim "✻ " lines.
  using InfoSink = std::function<void(const std::string&)>;
  void setInfoSink(InfoSink sink);
  // Background-job pump hook (jobs runtime, plans/2026-09-22 #5): called at
  // the TOP of every processAsyncBatch iteration on the worker thread; the
  // callback drains live job pipes/rings and returns the still-running
  // count. NO wake cadence: job pipes are multiplexed into the single
  // curl_multi_wait (JobFdsHook below) — output/EOF wakes the loop the
  // instant bytes land; the staged-kill grace rides JobDeadlineHook.
  // The 150ms park (kPumpIdleWakeMs) was REMOVED 2026-09-24 — it was the
  // idle-CPU spin; the constant survives only as a tombstone.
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
  /// Background-subagent hooks (the 2026-10-26 plan, Task 2) — the same
  /// triple the jobs use: pump at the loop top, fds + deadline in the
  /// single wait. The runner is worker-owned; the hooks fire on the
  /// worker thread.
  void setSubagentPump(JobPumpHook hook);
  void setSubagentFdsCollector(JobFdsHook hook);
  void setSubagentDeadlineProvider(JobDeadlineHook hook);
  InfoSink infoSinkSnapshot() const;

  // Rate limiting
  void setRateLimiterConfig(const LLMRateLimiter::Config& config);
  LLMRateLimiter::Config getRateLimiterConfig() const;
  LLMRateLimiter::RateLimitStatus getRateLimitStatus() const;
  void resetRateLimiter();

  // Inference settings getters/setters (runtime configurable).
  //
  // Each setter updates both the top-level `config_` field AND, when
  // `config_.providers` is non-empty, the matching field on EVERY Provider
  // in the pool, then atomically rebuilds the rotator pool — so the change
  // takes effect on the very next request. Without that propagation, the
  // multi-provider path (which reads from `Provider.<field>` per-attempt in
  // buildRequestBody) would silently ignore @setmodel, @settemp, etc.
  // getters return the top-level value (back-compat: the value the admin
  // just set; also the value legacy single-key configs see).
  void setTemperature(double temp);
  double getTemperature() const { std::lock_guard<std::mutex> lock(mutex_); return config_.temperature; }
  void setTopP(double topP);
  double getTopP() const { std::lock_guard<std::mutex> lock(mutex_); return config_.topP; }
  void setTopK(int topK);
  int getTopK() const { std::lock_guard<std::mutex> lock(mutex_); return config_.topK; }
  void setMaxTokens(int maxTokens);
  int getMaxTokens() const { std::lock_guard<std::mutex> lock(mutex_); return config_.maxTokens; }
  void setPresencePenalty(double penalty);
  double getPresencePenalty() const { std::lock_guard<std::mutex> lock(mutex_); return config_.presencePenalty; }
  void setRepetitionPenalty(double penalty);
  double getRepetitionPenalty() const { std::lock_guard<std::mutex> lock(mutex_); return config_.repetitionPenalty; }
  void setFrequencyPenalty(double penalty);
  double getFrequencyPenalty() const { std::lock_guard<std::mutex> lock(mutex_); return config_.frequencyPenalty; }
  void setSeed(int seed);
  int getSeed() const { std::lock_guard<std::mutex> lock(mutex_); return config_.seed; }
  // Resolved context window in tokens (the MODEL's context length, from the
  // catalog in setModel/init; model is authoritative). This is the value the
  // status bar divides against. 0 = unresolved (unknown model, no explicit
  // config} — UI must surface that, not silently guess.
  long long getMaxContextTokens() const { std::lock_guard<std::mutex> lock(mutex_); return config_.maxContextTokens; }
  long long getReservedContextTokens() const;
  void setModel(const std::string& model);
  // Reset the session-peak occupancy gauge (model switch / session switch /
  // compaction): the next reported request re-establishes the peak.
  void resetWindowPeak();
  std::string getModel() const { std::lock_guard<std::mutex> lock(mutex_); return config_.model; }

  // One-shot synchronous GET <first-provider-apiUrl>/models, returning the
  // catalog of model IDs the active pool exposes. Empty on failure; this is
  // how the TUI populates the /model chooser (matches the rooms /models
  // pattern used by kimi-cli and opencode).
  std::vector<std::string> listModels();
  void setApiUrl(const std::string& url);

  // === Usage counters (for the status bar) =================================
  // Uploaded each time an HTTP 200 response carries `usage`. Sync + async
  // paths both accumulate here. Read-only accessors for the UI.
  struct UsageTotals {
    long long inputTokens = 0;   // cumulative prompt tokens, this session
    long long outputTokens = 0;  // cumulative completion tokens
    long long lastInputTokens = 0;   // of the most recent request (uncached)
    long long lastOutputTokens = 0;  // of the most recent request
    long long lastCacheReadTokens = 0;  // cached prefix re-read on the most
    // recent request (already inside lastInputTokens's prompt_tokens; kept
    // separate so callers can report cache-hit rate)
    // Session-monotonic window occupancy: max(lastInput+lastCacheRead)
    // observed. Falls ONLY on setModel/session switch/compaction (the
    // explicit resets) — providers re-tokenize the same history
    // differently, and a raw per-request drop reads as lost context.
    long long peakWindowTokens = 0;
    // The RESOLVED context window (the provider pool's floor, the config's
    // explicit value, or the catalog's — 0 = unresolved). The gauge's
    // denominator; the window rides with the counters so a CHILD's usage
    // snapshot carries its own denominator (a lane's gauge must not borrow
    // the parent's window).
    long long maxContextTokens = 0;
  };
  /// The usage sink: called with a SNAPSHOT of the counters after every
  /// request that reported usage (and after every compaction, so the gauge
  /// drops with it).
  ///
  /// It fires on the WORKER thread, OUTSIDE `mutex_` — a callback under the
  /// lock would deadlock (the sink's own path may call back into the
  /// client).
  using UsageSink = std::function<void(const UsageTotals&)>;
  void setUsageSink(UsageSink sink);
  UsageTotals usageTotals() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usageTotals_;
  }
  // Seed the counters from a persisted snapshot (see the usage-update site
  // in llama_client.cpp and agent.cpp setSession) so a resumed session's
  // status-bar gauge shows the last-known real context occupancy instead of
  // 0 until the first request completes. `promptTokens` is the FULL prompt
  // of the last recorded request (uncached + cache-read); stored as
  // lastInputTokens with cacheRead=0.
  void seedUsageTotals(long long promptTokens, long long inputTokens,
                       long long outputTokens) {
    std::lock_guard<std::mutex> lock(mutex_);
    usageTotals_.lastInputTokens = promptTokens;
    usageTotals_.lastCacheReadTokens = 0;
    usageTotals_.inputTokens = inputTokens;
    usageTotals_.outputTokens = outputTokens;
    usageTotals_.peakWindowTokens = promptTokens;
  }
  std::string getApiUrl() const { std::lock_guard<std::mutex> lock(mutex_); return config_.apiUrl; }
  void setApiKey(const std::string& key);
  std::string getApiKey() const { std::lock_guard<std::mutex> lock(mutex_); return config_.apiKey; }
  LlamaConfig getConfig() const { std::lock_guard<std::mutex> lock(mutex_); return config_; }

  // === Async multi-handle batch processor ============================
  // Spec: docs/superpowers/specs/2026-08-07-async-prompts-via-libcurl-multi.md
  //
  // Replaces the single-threaded generate() loop
  // with a curl_multi_perform-driven dispatch loop. N in-flight prompts
  // share ONE application thread (inferenceTid_) — libcurl's internal
  // poll drives overlapping HTTP transfers so a 30s LLM call on prompt
  // #1 doesn't block prompt #2 from getting its request into the wire.
  //
  // Zero new application threads. Worker reaping on stop() is
  // curl_multi_cleanup + curl_easy_cleanup, no std::thread joins (none
  // were spawned). The synchronous generate() path is preserved unchanged
  // for compaction summaries, tests, and the single-shot admin tools.
  //
  // `mailbox` is the inferenceTid_ MessageQueue<PromptRequest>; `running`
  // is the caller-owned run flag — the loop exits when it flips false.
  // `kMaxInflight` is the in-flight cap (see spec §8 Step 7); defaults
  // to 4 when 0 is passed.
  //
  // `controlSink`: invoked SYNCHRONOUSLY on the dispatch thread for every
  // PromptRequest{Control, verb} popped — used for engine-adjacent
  // one-shots that should run in mailbox order but never become turns
  // (e.g. "fetchModels", "compact"). May be null (then Control messages
  // are dropped with a WARN).
  //
  // `turnSink(true/false)`: fired when a Prompt turn is admitted to the
  // inflight list (busy start) and when the inflight list drains to empty
  // (busy end) — i.e. precisely the UI's BusyChanged pairing. Optional.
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
  // Run ONE turn on the CALLER'S thread through the same async state
  // machine processAsyncBatch drives — WITHOUT mailbox admission (the
  // caller's thread-local mailbox is never touched: children pumping on
  // the worker thread must not steal parent messages). The caller (the
  // SubagentRunner union pump) multiplexes many instances: it unions
  // collectWaitFds() across children, polls once, and calls
  // pumpActiveTurn() for every child with activity or an expired
  // nextDeadlineMs(). All engine guards (zombie-SSE low-speed, appdata
  // visible-delta watchdog, 429/5xx retry rotation, length-continue)
  // apply natively — this is the same machinery as the parent's turns.
  // Lifetime: one active turn per instance (beginTurn returns false if
  // turnActive()). The multi handle is owned by the instance and freed
  // ONLY at destruction (M8: a beginTurn after a finished turn REUSES
  // the existing handle).
  bool beginTurn(const std::string& prompt);
  /// Active curl sockets for the external turn (poll(2) ready); 0 when
  /// nothing is in flight. NEVER includes a mailbox fd.
  int collectWaitFds(struct pollfd* out, int max);
  /// Milliseconds until the next engine deadline (retry backoff,
  /// appdata-stall, curl timer), or -1 when nothing is pending.
  long long nextDeadlineMs();
  /// One non-blocking drive of the turn state machine (kick, perform,
  /// completions, retry re-arm). Returns true while the turn is live.
  bool pumpActiveTurn();
  bool turnActive() const;  // a beginTurn'd turn has not finished
  /// The finished turn's final content ("" while active). Captured from
  /// the Done path when the request was begun externally.
  std::string takeTurnResult();

  // API key-pool management for 429 rotation. The pool is hot-swappable: a
  // call rebuilds the rotator atomically. The active key (config_.apiKey)
  // is always present in the pool; addApiKey/removeApiKey keep it in sync.
  // Pool helpers are NOT thread-safe with respect to a concurrent generate()
  // call — callers must serialize externally.
  void addApiKey(const std::string& key);
  bool removeApiKey(const std::string& keyOrLast4);
  std::vector<std::string> listApiKeys() const;        // full values; caller masks
  std::size_t apiKeyCount() const;
  void clearApiKeys();

  // Multi-provider pool management (preferred over addApiKey family). Each
  // entry in config_.providers is one (url, key, model, knobs) triple, so the
  // rotator can load-balance AND shape requests per-provider. Appending a
  // Provider triggers rebuildKeyPool() hot; removing one by index/name does
  // the same. listProviders returns the full Provider values (caller masks
  // apiKey before display). Same thread-safety caveat as above.
  void addProvider(const Provider& p);
  bool removeProviderByIndex(std::size_t idx);
  bool removeProviderByName(const std::string& name);
  std::vector<Provider> listProviders() const;        // full values; caller masks
  std::size_t providerCount() const;


private:
  LlamaConfig config_;
  mutable std::mutex mutex_;

  // === External-drive state (P3) ==========================================
  CURLM* externalMulti_ = nullptr;  // owned; freed on destruction
  std::string externalResult_;      // captured at the external Done sites
  /// P3 grouping hook (M8: private, non-owning). Lifetime: the Agent
  /// owns the runner and declares `llama_` BEFORE `subagents_`, so the
  /// runner dies FIRST; ~LlamaClient never dereferences it. The worker
  /// only reads it inside tool rounds, which cannot outlive Agent::stop.
  SubagentRunner* subagentRunner_ = nullptr;

  /// Blocks 3..5.5 of the dispatch loop (kick, perform, completions,
  /// retry re-arm, pre-wait drain) — everything except admission and the
  /// blocking wait. Called by processAsyncBatch and pumpActiveTurn.
  void pumpCore(CURLM* multi, const ReplySink& replySink,
                const TurnSink& turnSink);
  /// Block 0.5: appdata-stall expiry (rotate-once chain). Shared by both.
  void handleAppdataExpiry(CURLM* multi, const ReplySink& replySink,
                           const TurnSink& turnSink);
  /// Per-request setup (the enqueueRequest lambda body, extracted).
  void enqueueRequestImpl(PromptRequest& req, CURLM* multi,
                          const ControlSink& controlSink,
                          const TurnSink& turnSink, bool external);

  // (The in-memory compaction summary cache is RETIRED — the
  // `compactions` table is the durable source (the memory-system fixes
  // plan, Task 6): request-build reads latestCompaction() and the shape
  // survives restart; the old std::map died with the process and left
  // forced /compact a no-op.)

 public:
  // Cached-or-fresh plain-text summary of `overflow` (oldest-first rows) for
  // a session. Returns "" when summarization failed or produced nothing —
  // the caller MUST fall back to the plain sliding window on "".
  // `prevSummary` non-empty = the CONSOLIDATING UPDATE (the
  // memory-system fixes plan, Task 3): the previous checkpoint is
  // embedded so the model returns ONE consolidated summary covering
  // both spans — never a stack.
  std::string compactedHistorySummary(const std::string& sessionId,
                                      const std::vector<Message>& overflow,
                                      const std::string& prevSummary = "");

 private:
  std::shared_ptr<ContextManager> ctxManager_;
  std::string currentSessionId_;
  std::shared_ptr<ToolManager> toolManager_;
  /// The memory-block injection rides the system prompt ✓ — off for a
  /// subagent child ✓ (the seed is its handoff ✓ — see setMemoryInjection).
  /// WORKER-THREAD-ONLY ✓ — written before the turn ✓, read once per
  /// request build ✓ (no synchronization needed ✓ — same thread ✓).
  bool memoryInjection_ = true;
  std::string systemPrompt_;
  std::string currentSchema_;
  Json::Value responseFormat_;
  std::map<std::string, Json::Value> schemas_;

  // === Async dispatch wiring (Step 5) ============================
  // See the public setter docs for the contract. These are read under
  // mutex_ once at processAsyncBatch entry (the dispatch loop captures
  // local copies before any curl multi work) so concurrent setter calls
  // from the caller's admin-command path can't race with a
  // mid-flight request reading stale values.
  ReplySink replySink_;
  // Snapshot for member-context emission (stepInflight's pre-tool-call
  // feedback) without holding mutex_ across curl work.
  ReplySink replySinkSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return replySink_;
  }

  // Streaming sink; snapshot at each generate()/performWithRotation entry so
  // mid-flight setter swaps can't race the curl callback.
  StreamSink streamSink_;
  ToolEventSink toolEventSink_;
  InfoSink infoSink_;
  UsageSink usageSink_;
  JobPumpHook jobPump_;
  JobFdsHook jobFdsHook_;
  JobDeadlineHook jobDeadlineHook_;
  JobPumpHook subagentPump_;
  JobFdsHook subagentFdsHook_;
  JobDeadlineHook subagentDeadlineHook_;

  // Steer queue (see steer() above) — own mutex; the generate() loop drains
  // it without touching mutex_, so no interaction with config locks.
  mutable std::mutex steerMutex_;
  // A queued steer. `notice` marks the ENVIRONMENT's messages (a settle
  // notice ✓) — they ride as developer/message events in the typed log
  // (the operator's steers are user messages ✓).
  struct SteerEntry {
    std::string text;
    bool notice = false;
    /// The UI one-liner for a NOTICE (a job/subagent settle ✓) — DISPLAY
    /// ONLY (the model never sees it ✓). Empty = the generic fallback.
    std::string label;
  };
  std::deque<SteerEntry> steerQueue_;

  /// The UI echo for an injected message. A NOTICE (a job/subagent settle
  /// ✓) echoes its LABEL — the environment speaking, NOT the operator's
  /// steer ✓ (the operator's steers keep the steer wording ✓).
  void emitSteerEcho(const SteerEntry& entry);
  /// The same echo for a COALESCED group (consecutive operator steers
  /// merged into one user message — the echo carries the merged text).
  void emitSteerEcho(bool notice, const std::string& label,
                     const std::string& text);

  // Cancel flag is in the public block above.

  // Rate limiter for LLM API
  std::unique_ptr<LLMRateLimiter> rateLimiter_;

  // Usage accounting (updated beside every rateLimiter_->recordUsage call).
  UsageTotals usageTotals_;

  // THE MEASURED PROMPT BASELINE (2026-10-31, the measured-baseline
  // compaction plan): the provider's own count of the last request's
  // prompt, and the newest history row id that count covered.
  //
  // WHY: the chars/4 token heuristic UNDER-estimates dense text by ~28%
  // (measured on minimax-m3.1-flash: a ~660KB body estimated at ~165K
  // tokens was counted at 192385), so the compaction trigger fired at
  // ~78% of the TRUE occupancy and the next request crossed the window
  // (provider 400: context_length). The provider's count is exact — it is
  // the occupancy baseline; the estimate only covers what was appended
  // after the anchor row.
  //
  // Invalidated on: compaction (the shape changes), a model switch (a
  // different tokenizer) and a session switch (the session guard below
  // rejects a foreign measurement).
  struct PromptMeasurement {
    long long promptTokens = -1;   // the provider's reported prompt_tokens
    long long anchorRowId = -1;    // the newest row id that count covered
    std::string sessionId;         // the session the count belongs to
    std::string model;             // the model that counted it
  };
  PromptMeasurement promptMeasurement_;

  // Feed one `usage` object into the rate limiter and the session counters
  // (used by the UI status bar). Called from every completion that carries
  // the usage field (sync loop, nudge loop, async batch).
  //
  // `anchorRowId` / `sessionId` / `model` describe the REQUEST that
  // produced this usage: they anchor the measured baseline (above).
  // Defaults keep the old call shape (no measurement recorded).
  void noteUsage_(const Json::Value& usage, long long anchorRowId = -1,
                  const std::string& sessionId = std::string(),
                  const std::string& model = std::string());

  /// THE USAGE SNAPSHOT PERSISTENCE (the gauge's durable twin ✓): the
  /// per-session usage KV ✓ — written after every request's usage ✓ AND
  /// after every compaction ✓ (the compaction lowers the peak ✓ — the
  /// snapshot must follow ✓, or a restart seeds the pre-compaction peak ✓).
  ///
  /// THE CALLER HOLDS mutex_ ✓ (a nested lock would deadlock ✓).
  void persistUsageSnapshot(const std::string& sessionId);

  /// Publish the counters to the usage sink (the per-child usage channel).
  ///
  /// The snapshot is taken UNDER the lock ✓ (the counters and the resolved
  /// window are consistent ✓) and the sink is called AFTER the lock is
  /// released ✓ — a callback under `mutex_` would deadlock ✓.
  ///
  /// The window is read as the member `config_.maxContextTokens` INSIDE the
  /// lock scope ✓ — NOT through `getMaxContextTokens()` ✓ (that accessor
  /// takes `mutex_` itself and `std::mutex` is not recursive ✓).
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
  // — when set, the call runs on THAT pool (the role-dispatched pool — the
  // qt-irc-test port: the bot's generateDistill hands performWithRotation a
  // role-filtered rotator and the global one stays untouched, so a
  // background distill call never disturbs the chat rotation's round-robin).
  // Null = the general chat pool.
  std::string doRawGenerate(const std::string& prompt,
                            const std::string& systemPrompt = std::string(),
                            const ApiKeyRotator* altRotator = nullptr);

  // Perform one HTTP request through the rotator-driven 429/5xx retry
  // policy. Unlike the old (curl, body) signature, this takes the request
  // *ingredients* (messages, tools, responseFormat, sendToolChoice): on each
  // attempt it asks the rotator for the current Provider, calls
  // buildRequestBody() to shape the per-provider JSON body (top_k on/off,
  // max_tokens_param, response_format toggle, etc.), sets CURLOPT_URL to
  // that provider's apiUrl, sets Authorization from provider.apiKey, and
  // issues the request. On a successful (200) response it calls
  // rotator.advanceForNextRequest() so the next request round-robins to the
  // next provider — free load balancing across non-429ing providers.
  //
  // `sendToolChoice`: true -> "auto", false -> "none". Pass true for the
  // initial request; false for nudges/retries where we want a plain text
  // reply, not another tool call.
  //
  // NOTE: must be called WITHOUT mutex_ held (it invokes curl_easy_perform
  // which can block on network).
  // `stream` — this logical request streams via SSE when the per-attempt
  // provider allows it (provider.sendStream). The SSE body is folded into a
  // synthesized non-streaming chat-completion body so the generate() parse/
  // nudge/tool-loop paths are unchanged; each delta additionally reaches
  // streamSink_ live.
  struct RetryResult {
    CURLcode curlRes = CURLE_OK;
    long httpCode = 0;
    std::string body;
    /// True when the SERVING attempt shipped native OpenAI tools (the
    /// provider opted in AND a tools array was built). The caller uses it
    /// to interpret the reply shape: native replies are PROSE + server-
    /// structured tool_calls — the manual-mode strict-envelope contract
    /// (validation + nudge) does not apply (operator ruling 2026-10-16:
    /// the industry-standard native path; no model-specific envelope
    /// machinery).
    bool nativeToolsShipped = false;
  };
  RetryResult performWithRotation(CURL* curl,
                                  const Json::Value& messages,
                                  const Json::Value& tools,
                                  const Json::Value& responseFormat,
                                  bool sendToolChoice,
                                  bool stream = false,
                                  const ApiKeyRotator* altRotator = nullptr);

  // === Async multi-handle state machine (spec §2.2, §3) ============
  //
  // One InflightRequest per concurrent PromptRequest. The inference
  // thread holds a std::vector<InflightRequest> (or unique_ptr to
  // them, if forward-declaring later) and drives each via
  // stepInflight() on every curl_multi_info_read completion.
  //
  // Lifetime: created when a PromptRequest is dequeued from the
  // mailbox (spec §2.3 step 1), destroyed when phase reaches Done
  // (spec §2.3 step 4). The CURL* easy handle inside is owned by the
  // InflightRequest (curl_easy_init at construction, curl_easy_cleanup
  // at destruction). The multi handle (CURLM*) is owned by the loop,
  // not by the InflightRequest — it's remove'd from multi at
  // completion, never bound to the request's lifetime beyond that.
public:
  enum class InflightPhase {
    BuildingBody,         // initial entry; about to construct first HTTP attempt
    InflightHTTP,         // curl_easy added to multi, awaiting completion
    ParsingReply,         // got a 200; parsing envelope + deciding next move
    ToolCallPending,      // model returned tool_calls; will re-arm with tools results
    NudgePending,         // malformed envelope; will re-arm with nudge message (1x only)
    AwaitingRetryBackoff, // 429/5xx; sleeping until retryReadyAt
    Done                  // final reply emitted (or fatal error); cleanup next
  };

private:

  struct InflightRequest {
    /// Out-of-line dtor + move (P3): the inflight_ list member makes
    /// ~InflightRequest odr-reachable from every TU that includes this
    /// header — unique_ptr<SseState>'s dtor must stay .cpp-only (opaque).
    /// The out-of-line move keeps push_back(std::move(ireq)) working
    /// (a user-declared dtor would otherwise delete the implicit move).
    InflightRequest() = default;
    ~InflightRequest();
    InflightRequest(InflightRequest&&) noexcept;

    // The original PromptRequest, captured by value at construction.
    std::string prompt;

    // The full prompt after memory recall + skill-state injection
    // (spec §3.7). Built once at construction under dbMutex_/SkillManager
    // locks, then frozen for the lifetime of the request.
    std::string fullPrompt;

    // curl handles. easy is per-request (init/cleanup tied to this
    // struct's lifetime). multi is borrowed from the loop — set by
    // the loop on add, cleared on remove; we never init/cleanup multi
    // from here.
    CURL* easy = nullptr;
    CURLM* multi = nullptr;  // borrowed, not owned

    // Per-attempt HTTP response accumulators. Reset on each re-arm.
    std::string responseBody;
    std::string retryAfterThisAttempt;
    long lastHttpCode = 0;
    CURLcode lastCurlRes = CURLE_OK;

    // Monotonic request ID assigned in processAsyncBatch's drain loop
    // (atomic counter local to that call). Lets dispatch-loop log lines
    // correlate which InflightRequest saw which HTTP failure — without
    // this, under kMaxInflight=4 the operator can't tell whether two
    // `[generate]` log entries belong to one mid-flight request or two
    // concurrent ones. Printed in every InflightHTTP error + retry log.
    uint64_t reqId = 0;

    // The newest history row id this request SHIPPED (the db rowid of the
    // last message in the assembled history). It is the anchor for the
    // provider's measured prompt count: when the response's usage arrives,
    // the count is recorded as "the occupancy of everything up to this
    // row", so the next turn's compaction floor = that count + the rows
    // appended since (2026-10-31, the measured-baseline compaction plan).
    // -1 = no history (the measurement is then unusable).
    //
    // Phase 3: the id space is the LOG's (the event seqs ✓) — the log is
    // the record, so the anchor names an event seq ✓ (0 = nothing usable).
    long long promptAnchorRowId = -1;

    // The current tool round's event seqs (Phase 3): the assistant's reply
    // and the last tool result. The in-memory messages of the round name
    // them, so the id mapping stays index-aligned with `messages` ✓.
    long long roundAssistantSeq = 0;
    long long roundResultsSeq = 0;

    // Per-attempt header list anchor. setopts live on the easy handle
    // (CURLOPT_HTTPHEADER), but the slist memory is owned by us — curl
    // borrows the pointer until the request is sent (i.e. until
    // curl_easy_perform returns, OR until curl finishes the in-flight
    // transfer in the async case). The post-I/O cleanup path frees this
    // list (curl_slist_free_all) and resets CURLOPT_HTTPHEADER to nullptr
    // so a stale pointer can't survive the next attempt's fresh append.
    // buildAndStartAttempt populates this; the I/O dispatch caller frees it.
    struct curl_slist* attemptHeaders = nullptr;

    // Per-attempt serialized request body. Set by buildAndStartAttempt;
    // kept on the InflightRequest so curl's CURLOPT_POSTFIELDS pointer
    // stays valid for the in-flight transfer (in the async path the body
    // must outlive the buildAndStartAttempt call; in the sync path it
    // lives at least until curl_easy_perform returns, matching the prior
    // local-body lifetime).
    std::string requestBody;

    // Per-request rotation state. Spec §3.4: each InflightRequest
    // has its OWN ApiKeyRotator, isolated from other in-flight
    // requests' retry state. The global keyRotator_ is only bumped
    // (via advanceForNextRequest) on success — no mutex held during
    // HTTP flights.
    //
    // INLINE STORAGE IS INTENTIONALLY AVOIDED: ApiKeyRotator owns a
    // mutable std::mutex (api_key_rotator.h:95), and std::mutex is
    // non-copyable AND non-movable (its move ctor is explicitly
    // deleted). The InflightRequest needs to live in a std::list so
    // it can be erase'd + push_back'd without perlite relocation; a
    // list node never moves, but constructing a new node STILL needs
    // to materialize the InflightRequest value, and list's push_back
    // forwards through allocator construct which requires move-or-
    // copy of the element type. Wrapping as unique_ptr defers the
    // mutex-stays-put invariant to heap storage: moving the
    // InflightRequest just bumps the unique_ptr (8-byte move).
    // Instantiation site: processAsyncBatch constructs the rotator
    // from keyRotator_.keys() via make_unique per request (spec §3.4
    // wiring — Step 5).
    std::unique_ptr<ApiKeyRotator> perRequestRotator;

    // Envelope + tool-call state. messages grows across iterations
    // as tool results are appended (spec §3.1). One request may drive
    // multiple curl_multi_add_handle/easy cycles through these phases.
    Json::Value messages;             // system + conversation + user (and tool) messages
    // The durable row id of each message, index-aligned with `messages`:
    // 0 = "not a database row" (the system message, the checkpoint
    // summary, the length-continue's echo + nudge). The compaction
    // checkpoint's covers_id is the last NON-ZERO id of the span it
    // shadows — a real row, never a guess.
    std::vector<long long> msgRowIds;
    // The index of the checkpoint's summary message inside `messages`
    // (1 when a checkpoint is in the shape, -1 when there is none). The
    // summary is NOT part of the conversation the gate summarizes: it
    // reaches the summarizer as the consolidating update's `prev`.
    int checkpointMsgIndex = -1;
    // The compaction attempts this turn has spent (the request object
    // lives for the whole turn): a refused or failed compaction must not
    // cost a blocking summarizer round-trip on EVERY request of the turn.
    // Reset when a compaction lands.
    int compactionAttempts = 0;
    // The turn's ordinal in the log (the turn id every event carries ✓).
    long long turnId = 0;
    Json::Value responseFormatSnap;   // snapshot taken at request entry
    // build_request_body.h keeps `tools` + `sendToolChoice` on its
    // signature for caller API stability but ignores both under the
    // manual tool-call design. We carry them on the InflightRequest so
    // buildAndStartAttempt can mirror performWithRotation's args exactly
    // — today they're a no-op carry, but if the design ever backslides
    // to OpenAI native tool arrays the per-request snapshot is already
    // plumbed.
    Json::Value tools;
    bool sendToolChoice = true;
    int iteration = 0;                // 1..MAX_TOOL_ITERATIONS
    // The salvage-once guard for 400 context-length overflows
    // (deepseek-harness overflow map): the deterministic pruner runs once; a
    // second 400 → hard bail.
    bool recoveredFromContextOverflow = false;
    // Transient-transport retry budget (2026-09-27): a dead keepalive or a
    // refused/reset connection must rotate to the next provider instead of
    // surfacing "CURL error" in the TUI — same policy as 429/5xx, bounded
    // so a truly dead pool still fails honestly.
    int transportRetries = 0;
    // === Step 5 per-request snapshots ====================================
    // The synchronous generate() reads these off the LlamaClient globals
    // (config_, currentSessionId_, currentUser_) at the start of each
    // call. Under N=4 concurrency
    // each in-flight request would otherwise see whichever request was
    // dequeued last (the drain loop's setCurrent* setters race with the
    // curl multi dispatch). We freeze a snapshot at drain-time so the
    // coroutine reads ONLY off `req.*` and is immune to concurrent setter
    // calls from other PromptRequests being dequeued.
    //
    // Snapshots taken under mutex_ at drain-time, before the easy handle is
    // ever added to multi. stepInflight and emitReplyAndLog never touch the
    // LlamaClient globals directly — always `req.*Snap`.
    LlamaConfig cfgSnap;
    std::string systemPromptSnap;
    std::string sessionIdSnap;         // currentSessionId_ at drain time

    // === SSE streaming wiring ==============================================
    // buildAndStartAttempt swaps WriteCallback for SseWriteCallback iff
    // (streamRequest && provider.sendStream && sseState != nullptr). The
    // state object is OWNED by the request via sseOwner (InflightRequests
    // live in std::list — address-stable), created at BuildingBody when
    // cfgSnap.stream is on; sseState points at the owned object (or stays
    // null when streaming is off entirely).
    //
    // The sink binding points at streamSinkSnap — a per-request copy of the
    // StreamSink, snapshotted at drain time like the other *Snap fields so
    // a UI re-wire mid-flight can't flap the delta feed.
    std::unique_ptr<SseState> sseOwner;
    SseState* sseState = nullptr;   // == sseOwner.get() when streaming
    bool streamRequest = false;
    StreamSink streamSinkSnap;
    // One-shot latch: after a failed SSE attempt for THIS request we retry
    // once in plain mode and then keep plain for the rest of the request
    // (the sync path re-streams every iteration; per-request lockout is
    // strictly less chatty and provably can't loop).
    bool sseFallbackDone = false;

    // === Per-iteration envelope state (the coroutine's locals) ===========
    // Under the synchronous generate() these were function-local variables
    // that held their values across the multi-turn tool-call loop. The
    // coroutine requires them to persist across dispatch-loop strides, so
    // they live on the InflightRequest instead.
    //
    // `content`: the in-progress envelope string from the latest HTTP
    //   completion. Set by ParsingReply; consumed by ToolCallPending (as
    //   the assistant echo), by NudgePending (as the trigger to write a
    //   nudge against), and by Done (becomes finalContent once validated).
    std::string content;
    // finish_reason=="length" auto-continuation (bounded): raw partial
    // text accumulates across continuation requests; when the model stops,
    // content = parts + final slice, THEN envelope-validated as a whole
    // (the cut may be mid-JSON — concatenation heals it).
    std::string continuationParts;
    int continuationCount = 0;
    // `firstTurnRaw`: the ORIGINAL model output on the final-reply turn,
    //   captured BEFORE any nudge mutate the conversation. The synth
    //   fallback's WARN log correlates "model honored response_format
    //   originally, nudge re-broke it" vs "model has NEVER honored
    //   response_format". Mirrors generate():1281.
    std::string firstTurnRaw;
    // `nudgeCount`: 0..maxRetries(=2). Incremented on each nudge attempt;
    //   bounded so a chatty-non-compliant model can't loop forever.
    int nudgeCount = 0;

    bool nudged = false;              // set on first nudge; never re-nudge
    std::string finalContent;         // set when phase == Done
    bool external = false;  // P3: begun via beginTurn (result captured
                            // into externalResult_ at Done)

    // Step 4 back-compat: when the Step-4 synchronous-continuation seam
    // fires (now removed in Step 5, but kept as a flag so emitReplyAndLog
    // can skip ctxManager row writes — generate() logs them inline). Step
    // 5 leaves this false; emitReplyAndLog writes the rows. See the
    // emitReplyAndLog impl for the dual-write avoidance contract.
    bool skipLLMInternalLog = false;

    // Retry scheduling. Set when a 429/5xx decides to wait before
    // the next attempt; the loop polls steady_clock and re-arms
    // when retryReadyAt <= now (spec §3.2).
    std::chrono::steady_clock::time_point retryReadyAt{};

    // Per-request step counter for the 429-pool-exhausted fallback path
    // (AwaitingRetryBackoff entries where the origin sent NO Retry-After).
    // Mirrors driveHttpRetry's local fourXxPoolExhaustedRetries: each entry
    // to AwaitingRetryBackoff with no hint calls backoffFor429(count++),
    // producing 1s, 2s, 4s, 8s, 16s, 30s-cap with ±20% jitter — so a request
    // that 429s through multiple cooldowns waits progressively longer, and
    // 4 concurrent in-flight requests that 429 together wake at distinct
    // jittered offsets (don't re-collide at the next sliding-window tick).
    // Per-request (not per-rotator) so each new InflightRequest starts at
    // step 0; rotator's currentIndex_ rotation is independent.
    std::size_t rateLimitedAttempts = 0;

    // THE 429/5xx RETRY BUDGET (2026-11-20). The async engine has no retry
    // driver above it: before this budget a rate-limited request was parked
    // on backoff and retried FOREVER. The live 2026-11-19 run held one child
    // request for 93 minutes (19 retryable responses, the same reqId) while
    // the parent's turn waited on it. The wall clock starts at the FIRST
    // retryable response (time spent building the request is not the
    // provider's fault) and the counter backstops a fast origin that can
    // spin the pool. Exhaustion ships an honest error envelope — never
    // silence, never an infinite wait. Guarded by http_retry.h's
    // asyncRetryBudgetExhausted (the single source of truth for the limits).
    std::chrono::steady_clock::time_point retryBudgetStart{};
    bool retryBudgetStarted = false;
    int retryableResponses = 0;

    // Zombie-stream rotations used (LOW_SPEED abort recovery): caps the
    // mid-stream-stall rotation at exactly ONE fresh provider so a provider
    // whose LB reliably idle-kills long streams can't bounce the request
    // around the pool forever. Second stall → generic error path.
    int sseZombieRotations = 0;

    InflightPhase phase = InflightPhase::BuildingBody;
  };

  // P3: the inflight list (shared by the mailbox loop and the external
  // drive path; processAsyncBatch clears it at entry for parity).
  std::list<InflightRequest> inflight_;

  // Step the state machine for one InflightRequest. Called by
  // processAsyncBatch on every curl_multi_info_read completion AND
  // when retryReadyAt has elapsed (spec §2.3 step 4 and 5). Decides:
  //   - Done -> emitReplyAndLog (caller-owned cleanup of InflightRequest)
  //   - ToolCallPending -> re-arm easy with tool_result messages
  //   - NudgePending -> re-arm easy with nudge message
  //   - AwaitingRetryBackoff -> set retryReadyAt from Retry-After (or
  //     kFallbackRetryAfter), rotate perRequestRotator, mark phase
  //   - InflightHTTP -> curl_multi_add_handle, return
  // Returns true if the request should be re-added to `multi` (loop
  // re-adds on true). Returns false if the request is Done (loop
  // removes and cleans up).
  // 400-overflow salvage: rebuild req.messages with pruned tool payloads —
  // deterministic (no LLM call) and one-shot per request. Declared here so
  // the sync + async HTTP-error branches share it. Returns false when the
  // request has already had its one salvage attempt.
  bool salvageFromContextOverflow(InflightRequest& req);

  /// THE COMPACTION GATE (opencode's shape, 2026-11-11): the compaction
  /// runs BEFORE every request that ships a prompt — the first request of a
  /// turn, every tool round, every length-continue — not once per turn.
  /// The old placement (inside the first-entry message assembly) is why a
  /// long tool round could run the context past the window: the live run
  /// shipped eight in-turn requests with the estimate at 226K tokens while
  /// the provider's own count was 321K.
  ///
  /// The conversation is the request's own `messages` array (what the model
  /// sees), with `msgRowIds` mapping each message back to its durable row.
  /// When the gate fires it summarizes the oldest span, records the
  /// checkpoint (covers_id = the last REAL row of that span) and rebuilds
  /// the shape as [system][the summary][the token-priced tail].
  ///
  /// Worker-thread only (it runs on the dispatch loop's thread). Returns
  /// true when the request's shape changed.
  bool compactIfNeeded(InflightRequest& req);

 public:
  /// THE FORCED COMPACTION (the /compact verb ✓): the same fold-based
  /// compaction ✓ — the ceiling check is BYPASSED ✓ (the operator pays
  /// the round-trip on purpose ✓).
  ///
  /// ONE implementation ✓: the verb and the request-build gate share the
  /// core ✓ (the legacy path — the conversation_history rows + the
  /// `compactions` table — is gone ✓: it read a table nothing writes
  /// anymore ✓, so /compact always said "nothing to compact yet" ✓).
  /// Returns false when there was nothing to compact ✓.
  ///
  /// Worker-thread only ✓ (the summarizer is a nested LLM round-trip ✓).
  bool compactNow(const std::string& sessionId);

 private:
  /// The compaction core (the fold ✓ + the span ✓ + the summarizer ✓ +
  /// the bracket + the replacement ✓). `force` bypasses the ceiling ✓.
  bool compactSurface(const std::string& sessionId, long long window,
                      int& attempts, long long compactionId, bool force);

  /**
   * Append one typed event to a session's log (Phase 2).
   *
   * The session is the REQUEST's snapshot, not the client's current one:
   * the operator can switch sessions while a turn is in flight, and the
   * in-flight turn's events belong to the session that started it ✓.
   *
   * The payload's `surfaceOp` goes FIRST for the surface events — the
   * fold reads it with a scanner that takes the first match (so a match
   * inside the content can never shadow the real one).
   *
   * Returns the event's seq (0 = the write failed ✓) — the seq is the
   * log's id space (the anchor's anchor ✓).
   *
   * No-op without a context manager or without a session ✓.
   */
  long long appendEvent(const std::string& sessionId, const std::string& type,
                        const std::string& dataJson);

  /// The surface event's payload: the surfaceOp first, then the body. The
  /// op goes FIRST because the fold reads it with a scanner that takes the
  /// first match (jsoncpp sorts the keys, so it cannot be the body's own
  /// first member).
  static std::string surfacePayload(const Json::Value& body);

  /// The turn's ordinal in the log (the turn id every event carries).
  long long nextTurnId() { return ++turnCounter_; }

  std::atomic<long long> turnCounter_{0};

  bool stepInflight(InflightRequest& req);

  // Build the per-attempt curl_easy_setopt chain for one HTTP attempt
  // against `provider`. This is the multi-handle lift of `performWithRotation`'s
  // `perform` lambda body (llama_client.cpp:604-700): it sets URL, headers,
  // POSTFIELDS, WRITEDATA, HEADERDATA, and the static setopts
  // (WRITEFUNCTION, SSL, CONNECTTIMEOUT, TIMEOUT, MAXFILESIZE,
  // HEADERFUNCTION, all of which are set inside performWithRotation
  // today but can be safely re-set per attempt — they're idempotent).
  //
  // Caller holds the easy handle ready; this method does NOT call
  // curl_easy_perform. Returns the built request body string (kept
  // alive on the InflightRequest so curl's POSTFIELDS pointer remains
  // valid for the duration of the in-flight transfer).
  std::string buildAndStartAttempt(InflightRequest& req,
                                   const Provider& provider);

  // Emit the final reply (via a caller-supplied callback) + log the
  // assistant row to ContextManager. Called by stepInflight when phase
  // transitions to Done. The callback indirection keeps llama_client
  // decoupled from the reply-sink implementation. For now, llama_client
  // uses ctxManager_->logAssistantMessage (a ContextManager method) and
  // a function<> for the reply emit. The caller (processAsyncBatch)
  // wires the reply emit to a lambda that delivers the message.
  void emitReplyAndLog(InflightRequest& req,
                       std::function<void(const std::string& message)> emit);
};

} // namespace nexus

#endif

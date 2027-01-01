#include "agent.h"

#include "core/json_util.h"

#include "core/context_compaction.h"
#include "core/logger.hpp"
#include "core/memory_seed_main.h"
#include "core/model_catalog.h"
#include "tools/skill_manager.h"
#include "tools/job_registry.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <chrono>

namespace agent {

using namespace nexus;  // JSON primitives (core/json_util.h)

std::string Agent::newSessionId() {
  using clock = std::chrono::system_clock;
  const std::time_t now = clock::to_time_t(clock::now());
  std::tm tm{};
  localtime_r(&now, &tm);
  char buf[32];
  std::strftime(buf, sizeof(buf), "s-%Y%m%d-%H%M%S", &tm);
  return buf;
}

Agent::Agent(const Config& cfg) : cfg_(cfg) {
  sessionId_ = newSessionId();
  // Model catalog (context windows) lives on disk beside the database,
  // refreshed from models.dev on miss/staleness — nothing is hardcoded.
  nexus::catalogLoad(cfg_.dbPath + ".models.json");
  // A first run has no cache: pay ONE small fetch here (LLM-later paths all
  // resolve through the catalog and would otherwise all be dead).
  //
  // The refresh runs OFF the boot path (2026-12-11): it used to be a
  // SYNCHRONOUS fetch on this thread with a 20 s curl timeout, so every
  // start with a stale cache paid the FULL timeout before the TUI appeared
  // (the models.dev payload outgrew what the timeout could transfer). The
  // catalog is already loaded from disk; the refresh now runs in the
  // background and its outcome is logged there.
  if (nexus::catalogIsStale()) {
    nexus::catalogRefreshAsync(cfg_.dbPath + ".models.json");
  }
  ctx_ = std::make_shared<nexus::ContextManager>(cfg_.dbPath);
  tools_ = std::make_shared<nexus::ToolManager>();
  tools_->setContextManager(ctx_);
  if (!cfg_.webSearchApiKey.empty())
    tools_->setWebSearchApiKey(cfg_.webSearchApiKey);

  // Skills (qt-irc-test port, deepseek catalog/body split): discover from
  // the USER dir first and the PROJECT dir LAST so project wins collisions.
  // The catalog enters the system prompt via refreshMemorySystemBlock();
  // bodies reach the context only through the `skill` tool.
  skills_ = std::make_shared<nexus::SkillManager>();
  {
    const char* home = std::getenv("HOME");
    if (home && *home) {
      skills_->setSkillsDir(std::string(home) + "/.config/nexus-agent/skills");
      skills_->loadAllFromDir();
    }
    skills_->setSkillsDir(".nexus/skills");
    skills_->loadAllFromDir();
    tools_->setSkillManager(skills_);
  }
  if (!ctx_->ok()) {
    // DB failed to open (read-only fs, bad path, corruption): without the
    // guard, conversation history silently drops for the whole session.
    Logger::log("context store failed to open: " + cfg_.dbPath,
                Logger::ERROR, "agent");
  }
  // THE MEMORY MIGRATION ✓ (the phase-4 task 2 step 5 ✓ — the operator's
  // instruction ✓): the legacy KV's FACT rows become records ✓ (the store
  // ✓ — with their sketches ✓ — so they merge ✓ instead of accumulating
  // near-duplicates ✓). ADDITIVE ✓ (the KV rows stay ✓ — the operator's
  // facts keep the always-live channel ✓) and IDEMPOTENT ✓ (the
  // content-addressed id ✓) → the count is 0 after the first run ✓.
  {
    const int migrated = ctx_->migrateLegacyMemories();
    if (migrated > 0)
      Logger::log("[memory] migrated " + std::to_string(migrated) +
                      " legacy memory row(s) into records",
                  Logger::INFO, "agent");
  }

  llama_ = std::make_unique<nexus::LlamaClient>();
  llama_->init(cfg_.llama);
  if (!cfg_.systemPrompt.empty()) {
    llama_->setSystemPrompt(cfg_.systemPrompt);
  }
  // Chat-envelope grammar: strict {messages,tool_calls} shape.
  llama_->loadSchema("schemas/default.json");
  llama_->applySchema("default");
  llama_->setContextManager(ctx_);
   llama_->setToolManager(tools_);
   llama_->setSessionId(sessionId_);

   // DO NOT touchSession here (2026-10-20): the auto-created session has
   // zero messages; touching it registers last_used=NOW which makes it the
   // "most recent" in --resume's listSessions() ordering — stealing the
   // --resume slot from the REAL session with actual history. The session
   // is registered on the FIRST PROMPT SUBMIT (startWithSession or the
   // submit path), not at boot.
   // ctx_->touchSession(sessionId_);  // REMOVED — see above

   // Load the session's remembered memories into the system prompt preamble.
   // (At construction the worker isn't running; this is the one-time reload
   // for both the default "main" session and any session the CLI later picks.)
   refreshMemorySystemBlock();
  seedUsageFromSnapshot();

  // Background jobs (dsh packages/jobs port): registry is worker-thread
  // owned; tools + pump + settle sink all run on the worker (see the
  // threading contract in core/job_registry.h).
  jobs_ = std::make_shared<nexus::JobRegistry>();
  jobs_->setOwnerSession(sessionId_);
  tools_->setJobRegistry(jobs_);
  llama_->setJobPump([this] { return jobs_->pump(); });
  llama_->setJobFdsCollector([this](std::vector<int>& fds) {
    jobs_->collectWaitFds(fds);
  });
  llama_->setJobDeadlineProvider(
      [this] { return jobs_->nextKillDeadlineMs(); });
  // Settle notice delivery (dsh wakeup parity + the 2026-11-11 steering
  // rule): an UN-awaited settle reaches the model as a USER message — as a
  // STEER into the live turn when a turn is running (the model sees it at
  // the next step boundary, before any prompt queued behind it), else as a
  // synthetic PromptRequest so the next turn carries it. Mailbox send is
  // thread-safe; the sink fires on the worker thread.
  jobs_->setSettleSink([this](const nexus::JobSettle& settle) {
    // Output-surfacing contract (2026-10-08): the registry formats the
    // model's notice body (status + inline tail + spill path ✓) — the
    // model needs no second read unless it wants full logs.
    const std::string notice =
        "[background job " + settle.id + " finished]\n" +
        nexus::formatJobSettleBody(settle) +
        "\nFull output (if truncated): the spill path above; "
        "use job_output to stream more.";
    // THE ROW FLIP (the operator's pick, 2026-11-13): the transcript's
    // launch row becomes "background job <id> — <status>" ✓ — the
    // completion stays attached to its own job ✓. The status is the
    // EVENT's data ✓ (never parsed out of prose ✓).
    if (sink_) {
      AgentEvent ev;
      ev.type = AgentEvent::JobSettled;
      ev.jobId = settle.id;
      ev.jobStatus = nexus::jobStatusName(settle.status);
      ev.jobDetail = settle.detail;
      sink_(ev);
    }
    nexus::routeSettleNotice(
        turnLive_.load(),
        // THE ONE-LINER (the operator's pick): the notice's UI echo says
        // the job COMPLETED and that the notice was DELIVERED — never the
        // operator's "steered into the turn" wording ✓.
        [this, id = settle.id](const std::string& s) {
          llama_->steerNotice(s, "background job " + id +
                                        " — delivered to the turn");
        },
        // NO LIVE TURN: the notice becomes the next turn ✓ — the operator
        // still gets the one-liner ✓ (the delivery is the next turn ✓).
        [this, id = settle.id](const std::string& s) {
          if (sink_) {
            AgentEvent ev;
            ev.type = AgentEvent::Info;
            ev.text = "background job " + id +
                      " — completed (delivered as the next turn)";
            sink_(ev);
          }
          concurrency::send(
              inferenceTid_,
              nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt, s});
        },
        notice);
  });

  // One-shot subagent fork runtime (dsh packages/subagent port): the child
  // inherits the composed system prompt + the parent's completed-turn
  // history; its ToolEvents ride the parent's UI lane.
  subagents_ = std::make_shared<nexus::SubagentRunner>(
      ctx_, skills_, cfg_.llama,
      cfg_.toolsLibDir.empty() ? "tools/lib" : cfg_.toolsLibDir);
  subagents_->setSession(sessionId_);
  // THE CHILD STRIP ✓ — children ride the parent's composed system prompt,
  // which carries the marked main-seed section ✓; the strip removes it so
  // the child's system prompt is exactly the prompt without the section ✓
  // (the child keeps its OWN task-selected seed handoff ✓ — no duplicated
  // parent-seed tokens ✓).
  subagents_->setSystemPromptProvider([this] {
    return nexus::stripMainSeedSection(llama_->currentSystemPrompt());
  });
  subagents_->setToolEventForwarder(
      [this](const nexus::LlamaClient::ToolEvent& te) { forwardToolEvent(te); });
  // The memory CAPTURE (the 2026-11-16 memory system redesign, phase 4 ✓):
  // the distiller thread ✓ — it borrows the context manager ✓ (the JOIN
  // contract ✓ is the lifetime guarantee ✓ — stop() joins it before it
  // dies ✓). Off when the operator turned it off ✓
  // (`inference.memory_capture: false` ✓).
  if (cfg_.llama.memoryCapture) {
    // THE TRIGGER'S KNOBS ✓ (G5 Task 7): the config seam carries them ✓ —
    // setTrigger's zero-caller era is over ✓ (the audit's G5 ✓).
    capture_ = std::make_unique<nexus::MemoryCapture>(
        ctx_.get(), sessionId_,
        nexus::CaptureTrigger{cfg_.llama.memoryCaptureMinTokens,
                              cfg_.llama.memoryCaptureMinToolCalls});
    // THE CONDENSE POLICY ✓ (G5 Task 7): the kill switch + the
    // accumulation knob ✓ (the time gate is the policy's 24h default ✓ —
    // not a config knob per the plan ✓).
    nexus::CondensePolicy condensePolicy;
    condensePolicy.enabled = cfg_.llama.memoryCondense;
    condensePolicy.minNewRecords = cfg_.llama.memoryCondenseMinNewRecords;
    capture_->setCondensePolicy(condensePolicy);
    // THE INFO SINK ✓ (G6 — observability ✓): every capture outcome reports
    // to a UI Info row ✓ — the compaction Info's precedent ✓ (the Agent's
    // sink marshals ✓ — App::post ✓; the capture thread fires, main posts ✓).
    capture_->setInfoSink([this](const std::string& s) {
      if (sink_) sink_({AgentEvent::Info, s});
    });
  }
  /// Background children (the 2026-10-26 plan, Task 2): the wake triple
  /// (pump at the loop top, fds + deadline in the single wait) — the
  /// job-hook pattern, wired to the runner's registry.
  llama_->setSubagentPump([this]() -> int {
    subagents_->pumpBackground();
    return 0;  // the JobPumpHook shape: the jobs use a drain count; the
               // registry's drive is its own wake, nothing to report
  });
  llama_->setSubagentFdsCollector(
      [this](std::vector<int>& fds) {
        subagents_->collectBackgroundFds(fds);
      });
  llama_->setSubagentDeadlineProvider(
      [this] { return subagents_->backgroundDeadlineMs(); });
  /// The child event lane (Task 1 wiring + Task 3 routing): every child
  /// event rides the AgentEvent sink as ChildActivity — the UI owns the
  /// per-lane transcript buffers.
  subagents_->setChildEventSink([this](const auto& ce) {
    forwardChildEvent(ce);
  });
  /// The child's permission requests ride the PARENT's channel (the
  /// 2026-10-28 opencode port): the request is owned by the child, but
  /// only the root session answers it — the operator is asked in the
  /// parent, and the child's lane tints the blocked command meanwhile.
  subagents_->setGatedTools(cfg_.permissionGatedTools);
  subagents_->setPermissionForwarder(
      [this](const std::string& toolName, const rapidjson::Value& args,
             const std::string& childSession, const std::string& description) {
        return requestChildToolPermission(toolName, args, childSession,
                                           description);
      });
  /// The settle contract (the job-settle pattern): each finished
  /// background child reaches the model as a user message — steered into
  /// the live turn when one is running (2026-11-11), else as the next
  /// user turn. An un-awaited settle is never lost.
  subagents_->setSettleSink([this](const std::string& notice) {
    nexus::routeSettleNotice(
        turnLive_.load(),
        [this](const std::string& s) { llama_->steerNotice(s); },
        [this](const std::string& s) {
          concurrency::send(
              inferenceTid_,
              nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt, s});
        },
        notice);
  });
  tools_->setSubagentRunner(subagents_);
  // P3: the engine groups same-round subagent calls through the same
  // runner; the knobs come from config (subagent.max_parallel/max_depth).
  subagents_->setMaxParallel(cfg_.subagent.maxParallel);
  subagents_->setMaxDepth(cfg_.subagent.maxDepth);
  llama_->setSubagentRunner(subagents_.get());

  // === Plugin load: the ONLY tool path (qt-irc tool_manager port). The
  // manifest ships in the repo (tools/tools.json); plugins live in
  // tools/lib (CMake copies build output there). A failed manifest parse
  // keeps the PREVIOUS set (reload()'s contract); a failed .so just drops
  // that tool (reported in the report).
  tools_->setSession(sessionId_);
  tools_->setPluginLibDir(cfg_.toolsLibDir.empty() ? "tools/lib"
                                                   : cfg_.toolsLibDir);
  {
    const std::string manifest =
        cfg_.toolsConfigPath.empty() ? "tools/tools.json"
                                     : cfg_.toolsConfigPath;
    auto report = tools_->loadFromFile(manifest, /*force=*/true);
    if (!report.ok)
      Logger::log("tool manifest load FAILED: " + manifest,
                  Logger::ERROR, "agent");
    else
      Logger::log("tools: " + std::to_string(report.loadedNames.size()) +
                      "/" + std::to_string(report.totalAttempted) +
                      " plugins loaded from " + manifest,
                  Logger::INFO, "agent");
  }

  // MCP inbound servers (Stage 2): eager connect on THIS (main) thread,
  // before the worker spawns — the only cross-thread interaction is the
  // worker calling dispatcher closures later (each closure touches its
  // own client, serially). Failures are never fatal: one row per server.
  if (!cfg_.mcpServers.empty()) {
    mcpClients_ = std::make_unique<mcp::McpClientManager>();
    for (const auto& row : mcpClients_->connectAll(cfg_.mcpServers,
                                                   tools_.get(), 5000,
                                                   60000)) {
      const std::string noun = row.toolCount == 1 ? " tool" : " tools";
      const std::string text =
          row.ok ? "MCP '" + row.server + "': " +
                       std::to_string(row.toolCount) + noun +
                       (row.reason.empty()
                            ? ""
                            : " (" + row.reason + ")")
                     : "MCP '" + row.server + "': " + row.reason +
                           " — 0 tools";
      Logger::log(text, row.ok ? Logger::INFO : Logger::WARN, "agent");
      mcpPendingRows_.push_back(text);
    }
  }

  // ask_user channel: the plugin calls back through the C ABI; the
  // trampoline parks the worker on the same promise as before.
  tools_->setAskHandler(&Agent::askTrampoline, this);
  // Permission gate (2026-10-13, the unauthorized-edit incident): the
  // configured write-class tools require explicit operator approval —
  // the gate rides the SAME ask channel ask_user uses (park the worker
  // on the promise, the operator's keystroke resolves it).
  permissionMode_ = cfg_.permissionMode;
  tools_->setGatedTools(cfg_.permissionGatedTools);
  tools_->setPermissionHandler(
      [this](const std::string& name,
             const rapidjson::Value& args) -> nexus::ToolManager::Permission {
        return requestToolPermission(name, args);
      });
  // self_prompt channel: the plugin enqueues a follow-up turn onto this
  // agent's own mailbox (FIFO — it runs as the NEXT turn after the
  // current one drains). Mailbox send from the worker is thread-safe
  // (same contract as the job settle sink).
  tools_->setSelfPromptHandler(&Agent::selfPromptTrampoline, this);

  // Deliver the full held state (ctx/jobs/skills/ask/self-prompt/subagents/
  // session) into the loaded plugins' globals NOW: the ctor must be self-
  // sufficient. Previously the ONLY push lived in setSession/
  // startWithSession — a boot WITHOUT --session/--resume (default session)
  // never pushed, leaving actor-coupled plugins unwired (the live
  // "no self-prompt channel wired" failure: ask_user, background jobs,
  // skills, remember all dead in session-less boots).
  tools_->pushStateToPlugins();

  // Live streaming (SSE): reasoning + envelope-content deltas arrive on the
  // worker thread from the curl callback; the UI marshals via App::post on
  // its side of the sink. Tool activity surfaces as structured
  // ToolCallStart/ToolCallEnd events (below).
  llama_->setStreamSink(
      {[this](const std::string& d) {  // reasoning
         if (sink_) sink_({AgentEvent::ReasonChunk, d});
       },
       [this](const std::string& d) {  // content
         if (sink_) sink_({AgentEvent::TextChunk, d});
       }});
  // Final reply chunks (one per envelope messages[] entry) — the multi
  // engine's emitReplyAndLog fires these at turn Done.
  llama_->setReplySink([this](const std::string& s) {
    if (sink_) sink_({AgentEvent::ReplyChunk, s});
  });
  // Engine-level status notes (compaction firing, unresolved context
  // window): plain Info lines, dim "✻ " rows in the transcript.
  llama_->setInfoSink([this](const std::string& s) {
    if (sink_) sink_({AgentEvent::Info, s});
  });
  // THE COMPACTION SUMMARY (the 2026-12-12 B1 ruling): the summary is
  // CONTENT, not a status note — it rides its OWN event so the UI can
  // render it as markdown and persist it as a transcript row ✓ (the Info
  // channel above keeps the header note ✓ — the body never rides there ✓).
  //
  // THE BANNER'S COUNTS (the 2026-12-13 live audit — opencode parity): the
  // shadowed span's tokens ("in") and the summary's tokens ("out") ride
  // with the body so the UI can label the banner ✓.
  llama_->setCompactionSink(
      [this](const std::string& s, long long inTok, long long outTok) {
        if (!sink_) return;
        AgentEvent ev;
        ev.type = AgentEvent::CompactionSummary;
        ev.text = s;
        ev.compactionInTokens = inTok;
        ev.compactionOutTokens = outTok;
        sink_(ev);
      });
  // Structured tool events: the UI paints gutter-bullet rows directly from
  // these (see main.cpp ToolRow); they do NOT round-trip through Info text.
  // The SAME lane carries forked-subagent child tool events (the runner's
  // forwarder reuses forwardToolEvent).
  llama_->setToolEventSink(
      [this](const nexus::LlamaClient::ToolEvent& te) { forwardToolEvent(te); });

  // Wire the ask_user tool's question callback: it emits the question to the
  // UI, parks the worker on a promise, and resumes when the UI answers.
  // (ask_user is wired via setAskHandler above — the plugin calls
  // askTrampoline, which parks the worker on the promise below.)
}

// ask_user plugin trampoline (tool_abi.h): emits the question, parks the
// worker on a promise, resumes on answerAsk. Same promise body the old
// in-registry tool used.
int Agent::askTrampoline(const char* question, char* out, int outCap,
                         void* userData) {
  Agent* self = static_cast<Agent*>(userData);
  std::promise<std::string> p;
  std::future<std::string> fut = p.get_future();
  {
    std::lock_guard<std::mutex> lk(self->askMutex_);
    if (self->pendingAsk_) self->pendingAsk_->set_value("");  // supersede
    self->pendingAsk_ = &p;
    self->askPending_ = true;
  }
  if (self->sink_) self->sink_({AgentEvent::AskQuestion, question});
  std::string ans = fut.get();
  {
    std::lock_guard<std::mutex> lk(self->askMutex_);
    self->pendingAsk_ = nullptr;
    self->askPending_ = false;
  }
  if (outCap <= 0) return 0;
  std::snprintf(out, (std::size_t)outCap, "%s", ans.c_str());
  return 0;
}

void Agent::answerAsk(const std::string& answer) {
  std::promise<std::string>* p = nullptr;
  {
    std::lock_guard<std::mutex> lk(askMutex_);
    if (!pendingAsk_) return;
    p = pendingAsk_;
    pendingAsk_ = nullptr;
    askPending_ = false;
  }
  p->set_value(answer);
}

// Permission gate body (2026-10-13): parks the worker on the ask promise
// (identical flow to askTrampoline — the operator's UI paints the
// AskQuestion event, their next keystroke resolves it). Allow = y/yes
// (case-insensitive); anything else denies — the DENY direction is the
// safe default for an unattended/ambiguous answer.
nexus::ToolManager::Permission Agent::requestToolPermission(
    const std::string& toolName, const rapidjson::Value& args) {
  return askPermission(toolName, args, "");
}

/// A CHILD's permission request (the 2026-10-28 opencode port): the
/// child's blocked call asks THROUGH the parent — the operator answers in
/// the parent session, never inside the child. The child's lane tints the
/// blocked command while the request is pending (opencode's warning
/// color); the tint is cleared when the verdict arrives.
nexus::ToolManager::Permission Agent::requestChildToolPermission(
    const std::string& toolName, const rapidjson::Value& args,
    const std::string& childSession, const std::string& description) {
  // The pending marker goes out BEFORE the ask: the child's lane tints
  // the blocked command while the operator decides.
  if (sink_)
    sink_({AgentEvent::ChildPermissionPending, childSession, toolName});
  const std::string context =
      description.empty()
          ? (" in subagent " + childSession)
          : (" in subagent '" + description + "'");
  const nexus::ToolManager::Permission verdict =
      askPermission(toolName, args, context);
  if (sink_)
    sink_({AgentEvent::ChildPermissionResolved, childSession, toolName});
  return verdict;
}

/// The shared ask body (the permission gate): builds the question, parks
/// the worker on the ask promise (identical flow to askTrampoline — the
/// operator's UI paints the AskQuestion event, their next keystroke
/// resolves it), parses the verdict.
nexus::ToolManager::Permission Agent::askPermission(
    const std::string& toolName, const rapidjson::Value& args,
    const std::string& context) {
  // Mode gates (config permissions.mode): yolo never consults; session
  // honors prior grants (the operator approved once; edits flow until
  // restart). "ask" (default) prompts every gated call.
  if (permissionMode_ == "yolo") return nexus::ToolManager::Permission::Allowed;
  if (permissionMode_ == "session" && permissionGranted_.count(toolName))
    return nexus::ToolManager::Permission::Allowed;
  // Key argument for the prompt: path first, then the command-ish fields,
  // else the first string value — the operator needs WHAT, not the schema.
  std::string what;
  if (args.IsObject()) {
    for (const char* k : {"path", "file", "command", "sequence",
                          "pipeline", "pattern"}) {
      if (args.HasMember(k) && args[k].IsString()) {
        what = getString(args, k);
        break;
      }
    }
    if (what.empty()) {
      for (auto it = args.MemberBegin(); it != args.MemberEnd(); ++it) {
        if (it->value.IsString()) {
          what.assign(it->value.GetString(), it->value.GetStringLength());
          break;
        }
      }
    }
  }
  if (what.size() > 80) what = what.substr(0, 77) + "...";
  std::string question = "Allow " + toolName;
  if (!what.empty()) question += " (" + what + ")";
  if (!context.empty()) question += context;
  question += "? [y/n]";

  std::promise<std::string> p;
  std::future<std::string> fut = p.get_future();
  {
    std::lock_guard<std::mutex> lk(askMutex_);
    if (pendingAsk_) pendingAsk_->set_value("");  // supersede
    pendingAsk_ = &p;
    askPending_ = true;
  }
  if (sink_) sink_({AgentEvent::AskQuestion, question});
  std::string ans = fut.get();
  {
    std::lock_guard<std::mutex> lk(askMutex_);
    pendingAsk_ = nullptr;
    askPending_ = false;
  }
  for (auto& c : ans)
    c = (char)std::tolower((unsigned char)c);
  // Verdict parsing (operator rulings 2026-10-14): approval words allow
  // (session mode records the grant); the CANCEL marker (interrupt()) or
  // an EMPTY answer — the UI's "empty line passes" — is CANCELLED: no
  // verdict, NOT a refusal, the model may re-request next turn.
  // Everything else denies.
  if (ans == "(cancelled)" || ans.empty())
    return nexus::ToolManager::Permission::Cancelled;
  const bool allow = ans == "y" || ans == "yes" || ans == "always" ||
                     ans == "a";
  // Session mode: ANY approval (y/yes/always/a) grants the tool for the
  // rest of the session — the operator asked not to approve every
  // single edit (2026-10-13). Denials re-ask next call.
  if (allow && permissionMode_ == "session")
    permissionGranted_.insert(toolName);
  return allow ? nexus::ToolManager::Permission::Allowed
                : nexus::ToolManager::Permission::Denied;
}

// self_prompt plugin trampoline (tool_abi.h): queue a follow-up turn for
// this agent — the agentic self-improvement loop. Runs on the worker
// INSIDE the current turn's tool execution; the mailbox enqueue lands
// FIFO so the prompt becomes the NEXT turn after this one drains. Chain
// cap: bounded consecutive self-prompts; the next operator submit()
// resets the counter.
int Agent::selfPromptTrampoline(const char* prompt, void* userData) {
  Agent* self = static_cast<Agent*>(userData);
  if (!prompt || !*prompt) return -1;
  if (!self->running_.load()) return -1;  // stopping — don't queue
  const int prev = self->selfPromptChain_.fetch_add(1);
  if (prev >= self->kMaxSelfPromptChain) {
    self->selfPromptChain_.store(self->kMaxSelfPromptChain);  // clamp
    return -1;  // chain cap: operator input must intervene
  }
  // Operator-visible note so the queued turn isn't a mystery in the
  // transcript (dim info row; carries the chain budget).
  if (self->sink_) {
    std::string preview = prompt;
    if (preview.size() > 120) preview = preview.substr(0, 120) + "…";
    self->sink_({AgentEvent::Info,
                "self-prompt queued (chain " +
                    std::to_string(prev + 1) + "/" +
                    std::to_string(self->kMaxSelfPromptChain) +
                    ", runs next turn): " + preview});
  }
  concurrency::send(
      self->inferenceTid_,
      nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt,
                           std::string(prompt)});
  return 0;
}

void Agent::resumeSession(const std::string& name) { setSession(name); }

void Agent::seedUsageFromSnapshot() {
  nexus::ContextManager::MemoryEntry e;
  long long context = 0, inTok = 0, outTok = 0;
  bool any = false;
  try {
    // The parity gauge's snapshot key first; `usage.prompt_tokens` is the
    // LEGACY key written by pre-parity builds (a prompt-only occupancy) and
    // remains the fallback for sessions that predate `usage.context_tokens`.
    if (ctx_->getMemory(sessionId_, "usage.context_tokens", &e)) {
      context = std::stoll(e.value);
      any = true;
    } else if (ctx_->getMemory(sessionId_, "usage.prompt_tokens", &e)) {
      context = std::stoll(e.value);
      any = true;
    }
    if (ctx_->getMemory(sessionId_, "usage.input_tokens", &e)) {
      inTok = std::stoll(e.value);
      any = true;
    }
    if (ctx_->getMemory(sessionId_, "usage.output_tokens", &e)) {
      outTok = std::stoll(e.value);
      any = true;
    }
  } catch (const std::exception&) {
    any = false;  // corrupt snapshot — start the counters clean
  }
  if (any) {
    Logger::log("[usage-seed] session=" + sessionId_ +
                    " context=" + std::to_string(context) +
                    " in=" + std::to_string(inTok) +
                    " out=" + std::to_string(outTok),
                Logger::INFO, "agent");
    llama_->seedUsageTotals(context, inTok, outTok);
  }
}

void Agent::setSession(const std::string& name) {
  const std::string finalName =
      name.empty() ? newSessionId() : name;
  if (sessionId_ == finalName) return;
  sessionId_ = finalName;
  ctx_->touchSession(sessionId_);
  // NO BACKFILL (the operator's ruling, 2026-11-13): the legacy
  // conversation_history is NOT migrated into the typed log ✓ — the log is
  // the record ✓, and the legacy rows are not needed ✓. A session that
  // predates the log keeps its rows as the request build's fallback ✓
  // (the graceful path ✓) until the operator says otherwise.
  llama_->setSessionId(sessionId_);
  // THE PREVIOUS SESSION'S SHAPE DIES FIRST: clear the gauge and the measured
  // baseline, THEN seed this session's persisted snapshot (written by
  // LlamaClient::noteUsage_) so a resumed session shows its last-known real
  // occupancy instead of 0 until the first request completes. Missing/corrupt
  // keys leave the gauge at 0.
  llama_->resetContextGauge();
  seedUsageFromSnapshot();
  tools_->setSession(sessionId_);  // remember + job fencing read this
  tools_->pushStateToPlugins();
  if (jobs_) jobs_->setOwnerSession(sessionId_);
  if (subagents_) subagents_->setSession(sessionId_);
  // The memory CAPTURE follows the session ✓ — the watermark is per
  // session ✓ (the LOG is the watermark ✓), so the capture's cached
  // watermark is dropped ✓ and the new session's log is re-read ✓.
  if (capture_) capture_->setSession(sessionId_);
  // Rebuild the system prompt with this session's memory block — before
  // any turns run. Caller expects refreshMemorySystemBlock to be available.
  refreshMemorySystemBlock();
  if (sink_) sink_({AgentEvent::Info, "session: " + sessionId_});
}

void Agent::startWithSession(const std::string& name) {
  // Synchronous equivalent of setSession + start(): session news changes the
  // scope while the worker ISN'T running yet.
  sessionId_ = name.empty() ? newSessionId() : name;
  ctx_->touchSession(sessionId_);
  // NO BACKFILL (the operator's ruling, 2026-11-13): see setSession ✓.
  llama_->setSessionId(sessionId_);
  // Same ordering as setSession: clear the previous shape's gauge/measurement
  // BEFORE seeding this session's persisted occupancy.
  llama_->resetContextGauge();
  tools_->setSession(sessionId_);  // remember + job fencing read this
  tools_->pushStateToPlugins();
  if (jobs_) jobs_->setOwnerSession(sessionId_);
  if (subagents_) subagents_->setSession(sessionId_);
  if (capture_) capture_->setSession(sessionId_);
  refreshMemorySystemBlock();
  seedUsageFromSnapshot();
}

std::string Agent::sessionName() const { return sessionId_; }

// Parent UI lane for structured tool events — the engine's sink and the
// subagent runner's forwarder both route here (child tool activity paints
// the same gutter rows with the same shapes).
void Agent::forwardToolEvent(const nexus::LlamaClient::ToolEvent& te) {
  if (!sink_) return;
  AgentEvent ev;
  ev.type = te.start ? AgentEvent::ToolCallStart : AgentEvent::ToolCallEnd;
  ev.toolName = te.name;
  ev.toolArg = te.argPreview;
  ev.toolResult = te.resultPreview;
  ev.resultBytes = te.resultBytes;
  ev.resultMoreLines = te.resultMoreLines;
  ev.isError = te.isError;
  /// The background job's id (the launch row's key ✓ — the settle event
  /// carries the same id ✓).
  ev.jobId = te.jobId;
  /// The NATIVE tool-call id (the 2026-11-22 bundle, Task 4): the UI pairs
  /// a result row with ITS OWN call row through it ✓ — never by matching
  /// prose ✓.
  ev.toolCallId = te.callId;
  sink_(ev);
}

/// The child event lane forward (Task 3): one ChildActivity AgentEvent
/// per child stream event. Fired on the worker thread (inside the
/// parent's tool call or the registry's pump); the UI marshals via its
/// own App::post as usual.
void Agent::forwardChildEvent(
    const nexus::SubagentRunner::ChildEvent& ce) {
  if (!sink_) return;
  // THE USAGE EVENT (the per-child gauge's channel ✓): its OWN event type
  // ✓ (not an overloaded ChildActivity kind ✓ — the contract stays
  // explicit ✓) and TYPED payload ✓ (never parsed out of prose ✓).
  if (ce.kind == nexus::SubagentRunner::ChildEvent::Kind::Usage) {
    AgentEvent ev;
    ev.type = AgentEvent::ChildUsage;
    ev.childSession = ce.childSession;
    ev.childDescription = ce.description;
    ev.childBackground = ce.background;
    ev.childUsage = ce.usage;
    sink_(ev);
    return;
  }
  AgentEvent ev;
  ev.type = AgentEvent::ChildActivity;
  ev.childSession = ce.childSession;
  ev.childDescription = ce.description;
  ev.childBackground = ce.background;
  ev.childKind = (int)ce.kind;
  ev.text = ce.text;
  ev.toolName = ce.tool.name;
  ev.toolArg = ce.tool.argPreview;
  ev.toolResult = ce.tool.resultPreview;
  ev.resultBytes = ce.tool.resultBytes;
  ev.resultMoreLines = ce.tool.resultMoreLines;
  ev.isError = ce.tool.isError;
  /// The child's OWN tool-call id (the 2026-11-22 bundle, Task 4): the
  /// lane's result row is anchored under ITS OWN call row through it ✓.
  ev.toolCallId = ce.tool.callId;
  sink_(ev);
}

// Build the system prompt that goes out over the wire:
//   cfg.systemPrompt + skills catalog block + memory block for this session.
// The SKILLS CATALOG is phase 1 of the two-phase contract (deepseek port):
// names/descriptions go into the standing prompt; bodies arrive via the
// `skill` tool on demand. Memory lines live inside session scope "shared
// across resume/switch" so the SAME contents are visible to the LLM exactly
// when the model expects them (before the first user turn of every turn).
// Compose-on-every-rebuild: the skills catalog and the memory block must
// BOTH survive setSession() path switches.
void Agent::refreshMemorySystemBlock() {
  std::string sys = cfg_.systemPrompt;

  // Native-tools mode (industry standard; operator ruling 2026-10-16):
  // the manual-envelope "# Output Format" section teaches a JSON
  // contract this transport never asks for — swap it for the native
  // contract (prompts/native-output-format.md). TRANSPORT-mode-specific,
  // not model-specific: manual-envelope providers keep system.md intact.
  if (cfg_.llama.toolCallMode == nexus::ToolCallMode::native) {
    const std::string::size_type h =
        sys.find("\n# Output Format");
    if (h != std::string::npos) {
      const std::string::size_type next =
          sys.find("\n# ", h + 1);
      std::ifstream nativeFile("prompts/native-output-format.md");
      std::stringstream ss;
      ss << nativeFile.rdbuf();
      if (!ss.str().empty()) {
        sys = sys.substr(0, h + 1) + ss.str() +
              (next == std::string::npos ? std::string()
                                         : sys.substr(next));
        Logger::log("system prompt: native-tools Output Format section "
                    "swapped (prompts/native-output-format.md)",
                    Logger::INFO, "agent");
      }
    }
  }

  std::size_t skillCount = 0;
  if (skills_) {
    std::string catalog = skills_->buildCatalogBlock();
    if (!catalog.empty()) {
      sys += "\n\n# Available skills\n"
             "These skills extend your capabilities with pre-loaded "
             "instructions. Invoke the `skill` tool with a skill's `name` "
             "to load its full instructions before applying it.\n" +
             catalog;
      skillCount = skills_->listSkills().size();
    }
  }

  // THE MAIN SEED ✓ — the established-head set (query-INDEPENDENT ✓:
  // chain heads ranked confidence × recency, capped ✓), FACT ENTRIES ONLY
  // ✓ (the resumed surface already carries the compaction checkpoint ✓).
  // It fires on BOTH a fresh start AND a resume ✓ (this method runs at
  // construction and on every session switch ✓). An EMPTY store yields NO
  // section ✓. The child dispatch strips it ✓ (setSystemPromptProvider ✓).
  // COMPLEMENTARY, not a replacement ✓ — the per-request memory block
  // (buildMemoryBlock ✓, query-driven ✓) stays as it is ✓.
  if (ctx_) {
    const auto established =
        ctx_->selectEstablishedHeads("main", kMainSeedTokenBudget);
    std::vector<SeedEntry> entries;
    entries.reserve(established.size());
    for (const auto& r : established) {
      SeedEntry e;
      e.id = r.id;
      e.fact = r.fact;
      e.confidence = r.confidence;
      e.provenance = r.provenance;
      entries.push_back(std::move(e));
    }
    const auto snapshot = buildSeedSnapshot(entries, std::string(), sessionId_);
    const std::string section = mainSeedSection(snapshot);
    if (!section.empty()) sys += "\n\n" + section;
    // THE COMMITMENT ✓ — the snapshot's sha256 digest rides the SESSION KV
    // ✓ (seed.digest ✓ — the same auditability as the child handoff ✓,
    // which records seed.digest in the child's scope ✓). Recorded
    // UNCONDITIONALLY ✓ (an empty snapshot commits to its own digest ✓);
    // the internal-key filter (seed.* ✓) keeps it out of the model-facing
    // injection ✓.
    ctx_->setMemory(sessionId_, "seed.digest", snapshot.digest);
  }

  /// THE MEMORY BLOCK IS NOT COMPOSED HERE ✓ — the CLIENT owns it ✓
  /// (the 2026-11-16 memory system redesign, phase 4 §4 ✓): the injected
  /// records live in the SYSTEM PROMPT ✓ — outside the compacted span ✓ —
  /// so the block must be bounded by a TOKEN budget ✓ AND selected by
  /// SIMILARITY to the turn's prompt ✓ (not by recency ✓). Only the
  /// request path knows the query ✓ — so the block is composed per
  /// request ✓, in LlamaClient's request build ✓
  /// (ContextManager::buildMemoryBlock ✓).
  ///
  /// The operator's explicit facts (the legacy KV ✓) ride in that same
  /// block ✓ — one budget ✓, one owner ✓.

  // Always re-set (even when sys == cfg_.systemPrompt) — a session switch
  // may have shrunk the skill catalog to empty and the OLD composed prompt
  // must not linger in the client.
  llama_->setSystemPrompt(sys);
  if (skillCount > 0) {
    Logger::log("system prompt composed (skills=" +
                    std::to_string(skillCount) + ")",
                Logger::INFO, "agent");
  }
}

Agent::~Agent() {
  stop();  // worker drains first: no dispatcher can run after this point
  if (mcpClients_) mcpClients_->shutdownAll();  // staged kill + reap
}

void Agent::emitInfo(const std::string& text) {
  if (!sink_) return;
  AgentEvent ev;
  ev.type = AgentEvent::Info;
  ev.text = text;
  sink_(ev);
}

// Start the agent-inference worker via concurrency::spawn — the worker's
// mailbox (inferenceTid_) is the incoming work queue.
void Agent::start() {
  if (running_.exchange(true)) return;
  auto [tid, thd] = concurrency::spawn([this] { run(); });
  inferenceTid_ = tid;
  inferenceThread_ = std::move(thd);
  // The memory CAPTURE's thread ✓ — spawned AFTER the worker ✓ (the
  // capture's fork runs through the shared client ✓ — the worker must
  // exist before the capture can make a call ✓).
  if (capture_) capture_->start();
}

void Agent::stop() {
  if (running_.exchange(false)) {
    // A3: if ask_user parked the worker on a question, RESOLVE it before
    // joining — otherwise the join waits on a promise only the UI could
    // answer, and the app never exits.
    {
      std::lock_guard<std::mutex> lk(askMutex_);
      if (pendingAsk_) {
        pendingAsk_->set_value("");  // empty = unanswered; worker unwinds
        pendingAsk_ = nullptr;
        askPending_ = false;
      }
    }
    // Jobs teardown runs as a Control verb ON THE WORKER (registry is
    // worker-thread-only); sending before concurrency::stop() lets the
    // mailbox FIFO deliver it ahead of the wake.
    if (running_.load() && jobs_)
      concurrency::send(
          inferenceTid_,
          nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                                "shutdown"});
    // Abort any in-flight HTTP so an active transfer doesn't outlive the
    // 30-minute request timeout inside the shutdown path.
    llama_->cancelCurrent();
    // THE MEMORY CAPTURE ✓ — the JOIN contract ✓ (the jobs-registry
    // precedent ✓): the thread is stopped and joined HERE ✓ — after the
    // cancel ✓ (the cancel aborts the distiller's in-flight request ✓ so
    // the join does not wait out the HTTP timeout ✓) and BEFORE the
    // context manager and the llama client die ✓ (the members are
    // destroyed after stop() returns ✓).
    if (capture_) capture_->stop();
    /// Background children die with the process (the plan's ruling):
    /// cancel them BEFORE the worker joins — the registry teardown
    /// aborts their in-flight turns at the final pump.
    if (subagents_) subagents_->cancelAllBackground("app shutdown");
    if (inferenceTid_.id != std::thread::id()) {
      // Wake blocking receive() in the worker.
      concurrency::stop(inferenceTid_);
    }
    if (inferenceThread_.joinable()) inferenceThread_.join();
    Logger::log("agent stopped", Logger::INFO, "agent");
  }
}

bool Agent::submit(const std::string& text) {
  if (!running_.load()) return false;
  selfPromptChain_.store(0);  // operator input resets the self-prompt chain
  return concurrency::send(
      inferenceTid_,
      nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt, text});
}

void Agent::fetchModels() {
  if (!running_.load()) return;
  concurrency::send(inferenceTid_,
                    nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                                         "fetchModels"});
}

namespace {
// Read a UTF-8 prompt file; returns "" if missing — caller degrades.
std::string readPromptFile(const std::string& path) {
  std::ifstream f(path);
  if (!f.is_open()) return "";
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
}  // namespace

void Agent::initProject() {
  if (!running_.load()) return;
  concurrency::send(inferenceTid_,
                    nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                                         "init"});
}

void Agent::compactNow() {
  if (!running_.load()) return;
  concurrency::send(inferenceTid_,
                    nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                                         "compact"});
}

void Agent::requestDistill() {
  if (!running_.load()) return;
  concurrency::send(inferenceTid_,
                    nexus::PromptRequest{nexus::PromptRequest::Kind::Control,
                                         "distill"});
}

// Control-plane verbs (Control-kind PromptRequests): run synchronously on
// the dispatch thread, in mailbox order, never as inflight turns. Busy
// changes come EXCLUSIVELY from turn admission/drain (turnSink) — /compact
// and /init no longer hand-emit BusyChanged at all (that was Fix E's
// failure domain; the pairing is now structural).
void Agent::onControlPayload(const std::string& verb) {
  // One-child interrupt (the picker's ctrl+d): the registry lives on the
  // worker, so the request arrives through the CONTROL channel.
  if (verb.rfind("cancelChild:", 0) == 0) {
    const std::string child = verb.substr(std::string("cancelChild:").size());
    const bool hit = subagents_ &&
                     subagents_->cancelBackgroundChild(
                         child, "interrupted by the operator");
    if (sink_)
      sink_({AgentEvent::Info,
             hit ? ("subagent " + child + " — interrupting")
                 : ("subagent " + child + " — not running")});
    return;
  }

  if (verb == "fetchModels") {
    auto ids = llama_->listModels();
    if (sink_) sink_({AgentEvent::Info,
                      "models: fetched " + std::to_string(ids.size())});
    if (sink_) {
      std::string packed;
      for (const auto& id : ids) { packed += id; packed += '\n'; }
      sink_({AgentEvent::ModelsFetched, std::move(packed)});
    }
    return;
  }

  if (verb == "init") {
    if (sink_) sink_({AgentEvent::Info, "initializing project…"});
    std::string initPrompt = readPromptFile("prompts/init.md");
    if (initPrompt.empty()) {
      if (sink_) sink_({AgentEvent::Error, "prompts/init.md not found"});
      return;
    }
    // Init is just a normal prompt turn — enqueue it; the engine's turn
    // machinery covers busy + reply surface.
    concurrency::send(inferenceTid_,
                      nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt,
                                           std::move(initPrompt)});
    return;
  }

  if (verb == "distill") {
    // THE MANUAL DISTILL VERB ✓ (G5 Task 7): the capture thread is a
    // SEPARATE actor ✓ — the request is a flag + a wake ✓ (no turn, no
    // busy pairing ✓; the pass reports through its own log ✓ — Task 8
    // surfaces the outcome as an Info row ✓).
    if (!capture_) {
      if (sink_)
        sink_({AgentEvent::Info,
               "distill: the memory capture is OFF (inference.memory_capture)"});
      return;
    }
    if (sink_)
      sink_({AgentEvent::Info,
             "distill: requested — the capture pass runs within seconds"});
    capture_->requestDistill();
    return;
  }

  if (verb == "compact") {
    // BUSY PAIRING (operator ruling 2026-10-25: "shouldn't turn be
    // active?"): the summarizer is a real LLM round-trip — the UI must
    // show it. This verb runs INLINE on the worker, serialized with the
    // mailbox, so no turn admission can interleave with the pair — the
    // Fix E mismatch class can't occur here. The RAII guard drains to
    // "0" on EVERY exit path (the 2026-10-25 half-edit left the pair
    // dangling AND referenced a non-existent busy accessor).
    if (sink_) sink_({AgentEvent::BusyChanged, "1"});
    struct BusyDrain {
      Agent* self;
      ~BusyDrain() {
        if (self->sink_)
          self->sink_({AgentEvent::BusyChanged, "0"});
      }
    } busyDrain{this};
    if (sink_) sink_({AgentEvent::Info, "compact: requesting summary of context…"});
    try {
      // ONE COMPACTION IMPLEMENTATION (2026-11-14): the forced pass runs
      // the ENGINE's fold-based compaction ✓ — the same core the
      // request-build gate uses ✓ (the bracket + the replacement ✓).
      //
      // The legacy path (the conversation_history rows ✓ + the
      // `compactions` table ✓) read tables nothing writes anymore ✓ — so
      // /compact always answered "nothing to compact yet" ✓ (the
      // operator's live report: after --resume ✓ and after reloading the
      // session from /sessions ✓).
      if (!llama_->compactNow(sessionId_)) {
        if (sink_)
          sink_({AgentEvent::Info,
                 "nothing to compact yet (the log has no older span to "
                 "summarize)"});
      }
    } catch (const std::exception& e) {
      if (sink_) sink_({AgentEvent::Error, e.what()});
    }
    return;
  }

  if (verb == "cancelNudge") {
    // Wake-and-perform carrier (2026-09-25): the operator cancel flag is
    // honored by curl's XFERINFO callback, which only fires from
    // curl_multi_perform. The event-driven loop performs on WAKE — during
    // a silent provider stall the flag could sit unchecked forever and
    // Esc would not interrupt. cancelCurrent() enqueues this verb;
    // the doorbell wake guarantees a perform pass, the callback sees the
    // flag, and the transfer aborts. The verb itself does nothing — the
    // wake IS the fix.
    return;
  }
  if (verb == "reloadTools") {
    // In-flight tool reload (qt-irc @reloadtools port): force re-resolves
    // every plugin symbol; a bad manifest keeps the previous set.
    auto report = tools_->reload(/*force=*/true);
    tools_->pushStateToPlugins();
    if (sink_) {
      std::string msg = report.ok
          ? "tools reloaded: " + std::to_string(report.loadedNames.size()) +
                "/" + std::to_string(report.totalAttempted)
          : "tools reload FAILED — previous set kept";
      if (!report.failedNames.empty()) {
        msg += " (failed:";
        for (const auto& f : report.failedNames) msg += " " + f;
        msg += ")";
      }
      sink_({AgentEvent::Info, msg});
    }
    return;
  }
  if (verb == "shutdown") {
    // Worker-thread teardown (Actor stop path): TERM wave, grace, KILL
    // wave, synchronous reap — no settle notices (no reader is left).
    if (jobs_) jobs_->killAll();
    return;
  }
  if (verb == "shutdownHint") return;  // legacy no-op message
  if (sink_) sink_({AgentEvent::Error, "unknown control verb: " + verb});
}

// Worker's main loop: the agent worker IS the libcurl-multi dispatch loop
// (M1 of plans/2026-09-16-curl-multi-core.md). Mailbox entries that are
// Prompt-kind become InflightRequests in the engine; Control-kind run
// through onControlPayload inline. Turn admission/drain edges map exactly
// to BusyChanged events.
void Agent::run() {
  auto ctrl = [this](const std::string& verb) { onControlPayload(verb); };
  auto turn = [this](bool busy) {
    // The engine's BusyChanged pairing IS the turn-live flag: true at turn
    // admission, false once the inflight list drains. The settle routing
    // reads it to decide steer-into-the-live-turn vs the next prompt.
    turnLive_.store(busy);
    if (sink_) sink_({AgentEvent::BusyChanged, busy ? "1" : "0"});
  };
  llama_->processAsyncBatch(inferenceTid_, running_, /*kMaxInflight=*/1,
                            ctrl, turn);
  Logger::log("worker inbox done", Logger::INFO, "agent");
}

}  // namespace agent

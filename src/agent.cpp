#include "agent.h"

#include <json/json.h>

#include "core/context_compaction.h"
#include "core/logger.hpp"
#include "core/model_catalog.h"
#include "tools/agent_tools.h"

#include <fstream>
#include <sstream>

namespace agent {

Agent::Agent(const Config& cfg) : cfg_(cfg) {
  sessionId_ = kDefaultSessionId;
  // Model catalog (context windows) lives on disk beside the database,
  // refreshed from models.dev on miss/staleness — nothing is hardcoded.
  nexus::catalogLoad(cfg_.dbPath + ".models.json");
  // A first run has no cache: pay ONE small fetch here (LLM-later paths all
  // resolve through the catalog and would otherwise all be dead).
  if (nexus::catalogIsStale()) {
    std::string err;
    nexus::catalogRefresh(cfg_.dbPath + ".models.json", &err);  // best-effort
  }
  ctx_ = std::make_shared<nexus::ContextManager>(cfg_.dbPath);
  tools_ = std::make_shared<nexus::ToolManager>();
  nexus::registerBuiltinTools(*tools_);
  tools_->setContextManager(ctx_);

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

  // Register the default session in the sessions registry. Without this, a
  // run that never leaves "main" never lands in the sessions table — and
  // listSessions() selects FROM that table, so --resume and /sessions would
  // skip the very session the user just /quit out of.
  ctx_->touchSession(sessionId_);

  // Load the session's remembered memories into the system prompt preamble.
  // (At construction the worker isn't running; this is the one-time reload
  // for both the default "main" session and any session the CLI later picks.)
  refreshMemorySystemBlock();
  seedUsageFromSnapshot();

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
  // Engine-level status notes (compaction firing, unresolved context
  // window): plain Info lines, dim "✻ " rows in the transcript.
  llama_->setInfoSink([this](const std::string& s) {
    if (sink_) sink_({AgentEvent::Info, s});
  });
  // Structured tool events: the UI paints gutter-bullet rows directly from
  // these (see main.cpp ToolRow); they do NOT round-trip through Info text.
  llama_->setToolEventSink([this](const nexus::LlamaClient::ToolEvent& te) {
    if (!sink_) return;
    AgentEvent ev;
    ev.type = te.start ? AgentEvent::ToolCallStart : AgentEvent::ToolCallEnd;
    ev.toolName = te.name;
    ev.toolArg = te.argPreview;
    ev.toolResult = te.resultPreview;
    ev.resultBytes = te.resultBytes;
    ev.resultMoreLines = te.resultMoreLines;
    ev.isError = te.isError;
    sink_(ev);
  });

  // Wire the ask_user tool's question callback: it emits the question to the
  // UI, parks the worker on a promise, and resumes when the UI answers.
  if (auto* ask = nexus::getAskUserTool(*tools_)) {
    ask->setAskHandler([this](const std::string& q) -> std::string {
      std::promise<std::string> p;
      std::future<std::string> fut = p.get_future();
      {
        std::lock_guard<std::mutex> lk(askMutex_);
        if (pendingAsk_) pendingAsk_->set_value("");  // supersede any older ask
        pendingAsk_ = &p;
        askPending_ = true;
      }
      if (sink_) sink_({AgentEvent::AskQuestion, q});
      std::string ans = fut.get();
      {
        std::lock_guard<std::mutex> lk(askMutex_);
        pendingAsk_ = nullptr;
        askPending_ = false;
      }
      return ans;
    });
  }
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

void Agent::resumeSession(const std::string& name) { setSession(name); }

void Agent::seedUsageFromSnapshot() {
  nexus::ContextManager::MemoryEntry e;
  long long prompt = 0, inTok = 0, outTok = 0;
  bool any = false;
  try {
    if (ctx_->getMemory(sessionId_, "usage.prompt_tokens", &e)) {
      prompt = std::stoll(e.value);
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
  if (any) llama_->seedUsageTotals(prompt, inTok, outTok);
}

void Agent::setSession(const std::string& name) {
  const std::string finalName =
      name.empty() ? std::string(kDefaultSessionId) : name;
  if (sessionId_ == finalName) return;
  sessionId_ = finalName;
  ctx_->touchSession(sessionId_);
  llama_->setSessionId(sessionId_);
  // Seed the status-bar usage counters from this session's persisted
  // snapshot (written by LlamaClient::noteUsage_) so a resumed session
  // shows its last-known real context occupancy instead of 0 until the
  // first request completes. Missing/corrupt keys leave counters at 0.
  seedUsageFromSnapshot();
  if (auto* r = nexus::getRememberTool(*tools_))
    r->setSessionScope(sessionId_);
  // Rebuild the system prompt with this session's memory block — before
  // any turns run. Caller expects refreshMemorySystemBlock to be available.
  refreshMemorySystemBlock();
  if (sink_) sink_({AgentEvent::Info, "session: " + sessionId_});
}

void Agent::startWithSession(const std::string& name) {
  // Synchronous equivalent of setSession + start(): session news changes the
  // scope while the worker ISN'T running yet.
  sessionId_ = name.empty() ? std::string(kDefaultSessionId) : name;
  ctx_->touchSession(sessionId_);
  llama_->setSessionId(sessionId_);
  if (auto* r = nexus::getRememberTool(*tools_))
    r->setSessionScope(sessionId_);
  refreshMemorySystemBlock();
  seedUsageFromSnapshot();  // same 0-gauge fix as setSession
}

std::string Agent::sessionName() const { return sessionId_; }

// Build the system prompt that goes out over the wire:
//   cfg.systemPrompt + "\n\n" + memory block for this session.
// Memory lines live inside session scope "shared across resume/switch" in
// one place so the SAME contents are visible to the LLM exactly when the
// model expects them (before the first user turn of every turn).
void Agent::refreshMemorySystemBlock() {
  auto mems = ctx_->listMemories(sessionId_, 32);
  if (mems.empty()) return;
  std::string extra = "\n\n# Session memories (remembered facts — always live).\n";
  for (const auto& m : mems) {
    extra += "- " + m.key + ": " + m.value + "\n";
  }
  extra += "They persist restart/compaction. Use `remember` to update.";
  llama_->setSystemPrompt(cfg_.systemPrompt + extra);
  Logger::log("memory: injected " + std::to_string(mems.size()) +
                  " memories into system prompt",
              Logger::INFO, "agent");
}

Agent::~Agent() { stop(); }

// Start the agent-inference worker via concurrency::spawn — the worker's
// mailbox (inferenceTid_) is the incoming work queue.
void Agent::start() {
  if (running_.exchange(true)) return;
  auto [tid, thd] = concurrency::spawn([this] { run(); });
  inferenceTid_ = tid;
  inferenceThread_ = std::move(thd);
}

void Agent::stop() {
  if (running_.exchange(false)) {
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
  return concurrency::send(inferenceTid_,
                             AgentInboxMsg{AgentInboxMsg::Kind::Prompt, text});
}

void Agent::fetchModels() {
  if (!running_.load()) return;
  concurrency::send(inferenceTid_,
                    AgentInboxMsg{AgentInboxMsg::Kind::FetchModels, {}});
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
                    AgentInboxMsg{AgentInboxMsg::Kind::InitProject, {}});
}

void Agent::compactNow() {
  if (!running_.load()) return;
  concurrency::send(inferenceTid_,
                    AgentInboxMsg{AgentInboxMsg::Kind::CompactNow, {}});
}

// Worker's main loop. Blocks on receive(); the mailbox being stopped (via
// concurrency::stop() in Agent::stop()) is what ends receive() and so this
// loop; the queue is drained first.
void Agent::run() {
  AgentInboxMsg msg;
  while (concurrency::receive(msg)) {
    switch (msg.kind) {
      case AgentInboxMsg::Kind::FetchModels: {
        auto ids = llama_->listModels();
        // Opportunity to refresh the context-window catalog while we're
        // already on the network: staleness is time-based (7d), so this is
        // normally free. Errors fold into the same Info line.
        if (nexus::catalogIsStale()) {
          std::string cerr;
          if (nexus::catalogRefresh("", &cerr)) {
            if (sink_)
              sink_({AgentEvent::Info, "model catalog refreshed"});
          } else {
            Logger::log("[catalog] refresh failed at /models: " + cerr,
                        Logger::WARN, "agent");
          }
        }
        if (sink_) {
          sink_({AgentEvent::Info,
                 "models: fetched " + std::to_string(ids.size())});
        }
        if (sink_) {
          std::string packed;
          for (const auto& id : ids) { packed += id; packed += '\n'; }
          sink_({AgentEvent::ModelsFetched, std::move(packed)});
        }
        break;
      }
      case AgentInboxMsg::Kind::InitProject: {
        if (sink_) sink_({AgentEvent::BusyChanged, "1"});
        if (sink_) sink_({AgentEvent::Info, "initializing project…"});
        try {
          std::string initPrompt = readPromptFile("prompts/init.md");
          if (initPrompt.empty()) {
            if (sink_) sink_({AgentEvent::Error,
                              "prompts/init.md not found"});
            // Fix E: pair the BusyChanged(1) above — without this the early
            // break skips the busy=0 at the case tail and the 12.5Hz flush
            // timer stays armed forever (idle CPU after a failed /init).
            if (sink_) sink_({AgentEvent::BusyChanged, "0"});
            break;
          }
          std::string envelope = llama_->generate(initPrompt);
          Json::Value root;
          Json::CharReaderBuilder rb;
          std::string errs;
          std::istringstream iss(envelope);
          if (Json::parseFromStream(rb, iss, &root, &errs)) {
            for (const auto& m : root["messages"]) {
              const std::string line = m.get("message", "").asString();
              if (!line.empty() && sink_) sink_({AgentEvent::ReplyChunk, line});
            }
          }
        } catch (const std::exception& e) {
          if (sink_) sink_({AgentEvent::Error, e.what()});
        }
        if (sink_) sink_({AgentEvent::BusyChanged, "0"});
        break;
      }
      case AgentInboxMsg::Kind::CompactNow: {
        if (sink_) sink_({AgentEvent::BusyChanged, "1"});
        if (sink_) sink_({AgentEvent::Info,
                          "compact: requesting summary of context…"});
        try {
          // Pull the pending high-watermark compaction set, run the
          // summarizer, then rewrite the conversation as summary-plus-
          // recent. This is the "fresh context after /compact" shape, same
          // as kimi-cli.
          auto history = ctx_->getHistory(sessionId_, nexus::kHistoryFetchRows);
          if (history.empty()) {
            if (sink_) sink_({AgentEvent::Info, "nothing to compact yet"});
          } else {
            std::vector<nexus::CompactionMsg> cmsgs;
            cmsgs.reserve(history.size());
            for (const auto& m : history)
              cmsgs.push_back({m.id, m.role, m.content});
            // Use the RESOLVED model window from the llama client (catalog-
            // resolved at init/setModel), NOT the raw config value — the
            // config may pre-date catalog resolution, and unconfigured is 0.
            const long long window = llama_->getMaxContextTokens();
            if (window <= 0) {
              if (sink_)
                sink_({AgentEvent::Info,
                       "context window unresolved for model '" +
                           llama_->getModel() +
                           "' — set inference.max_context_tokens; refusing the "
                           "compaction call rather than guessing a window"});
            } else {
            auto plan = nexus::planCompaction(
                cmsgs, window, llama_->getReservedContextTokens(),
                nexus::kKeepRecentVerbatim);
            if (!plan.needed) {
              if (sink_)
                sink_({AgentEvent::Info,
                       "context is within the " +
                           std::to_string(window / 1000) +
                           "K token window — nothing to compact"});
            } else {
              if (sink_)
                sink_({AgentEvent::Info,
                       "compact: summarizing " +
                           std::to_string(plan.toSummarize.size()) +
                           " older message(s)…"});
              int summarized = (int)plan.toSummarize.size();
              int kept = (int)plan.recent.size();
              // Convert CompactionMsg → Message for the existing API
              std::vector<nexus::Message> overflowMsgs;
              overflowMsgs.reserve(plan.toSummarize.size());
              for (const auto& cm : plan.toSummarize) {
                nexus::Message m;
                m.id = cm.id;
                m.role = cm.role;
                m.content = cm.content;
                overflowMsgs.push_back(std::move(m));
              }
              std::string summary =
                  llama_->compactedHistorySummary(sessionId_,
                                                  overflowMsgs);
              if (!summary.empty()) {
                if (sink_)
                  sink_({AgentEvent::Info,
                         "compacted " + std::to_string(summarized) +
                             " older turns into one summary; keeping " +
                             std::to_string(kept) + " verbatim"});
              } else {
                if (sink_)
                  sink_({AgentEvent::Info, "summary was empty (still ok)"});
              }
            }
            }
          }
        } catch (const std::exception& e) {
          if (sink_) sink_({AgentEvent::Error, e.what()});
        }
        if (sink_) sink_({AgentEvent::BusyChanged, "0"});
        break;
      }
      case AgentInboxMsg::Kind::Prompt: {
        if (msg.text.empty()) break;
        if (sink_) sink_({AgentEvent::BusyChanged, "1"});
        try {
          // generate() persists BOTH the user row and the final assistant
          // row itself (llama_client.cpp sync path) and runs the full
          // bounded tool-call loop. Returns the strict envelope JSON; we
          // surface each messages[] entry as one reply chunk.
          std::string envelope = llama_->generate(msg.text);
          Json::Value root;
          Json::CharReaderBuilder rb;
          std::string errs;
          std::istringstream iss(envelope);
          if (!Json::parseFromStream(rb, iss, &root, &errs)) {
            if (sink_) sink_({AgentEvent::Error,
                              "invalid response envelope: " + errs});
          } else {
            for (const auto& m : root["messages"]) {
              const std::string line = m.get("message", "").asString();
              if (!line.empty() && sink_) sink_({AgentEvent::ReplyChunk, line});
            }
          }
        } catch (const std::exception& e) {
          if (sink_) sink_({AgentEvent::Error, e.what()});
        }
        if (sink_) sink_({AgentEvent::BusyChanged, "0"});
        break;
      }
      case AgentInboxMsg::Kind::ShutdownHint:
        break;
    }
  }
  Logger::log("worker inbox done", Logger::INFO, "agent");
}

}  // namespace agent

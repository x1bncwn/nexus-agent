#include "agent.h"

#include <json/json.h>

#include "core/context_compaction.h"
#include "core/logger.hpp"
#include "tools/agent_tools.h"

#include <fstream>
#include <sstream>

namespace agent {

Agent::Agent(const Config& cfg) : cfg_(cfg) {
  sessionId_ = kDefaultSessionId;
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

  // Load the session's remembered memories into the system prompt preamble.
  // (At construction the worker isn't running; this is the one-time reload
  // for both the default "main" session and any session the CLI later picks.)
  refreshMemorySystemBlock();

  // Live streaming (SSE): reasoning + envelope-content deltas arrive on the
  // worker thread from the curl callback; the UI marshals via App::post on
  // its side of the sink. Tool activity surfaces as Info events.
  llama_->setStreamSink(
      {[this](const std::string& d) {  // reasoning
         if (sink_) sink_({AgentEvent::ReasonChunk, d});
       },
       [this](const std::string& d) {  // content
         if (sink_) sink_({AgentEvent::TextChunk, d});
       }});
  llama_->setToolEventSink([this](const std::string& s) {
    if (sink_) sink_({AgentEvent::Info, s});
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

void Agent::setSession(const std::string& name) {
  const std::string finalName =
      name.empty() ? std::string(kDefaultSessionId) : name;
  if (sessionId_ == finalName) return;
  sessionId_ = finalName;
  ctx_->touchSession(sessionId_);
  llama_->setSessionId(sessionId_);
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
          auto history = ctx_->getHistory(sessionId_, 1000);
          if (history.empty()) {
            if (sink_) sink_({AgentEvent::Info, "nothing to compact yet"});
          } else {
            std::vector<nexus::CompactionMsg> cmsgs;
            cmsgs.reserve(history.size());
            for (const auto& m : history)
              cmsgs.push_back({m.id, m.role, m.content});
            auto plan = nexus::planCompaction(
                cmsgs, cfg_.llama.maxContextTokens,
                cfg_.llama.reservedContextTokens, cfg_.llama.contextWindow);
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

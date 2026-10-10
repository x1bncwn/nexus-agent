// subagent.cpp — see subagent.h for the port contract. Worker-thread-only.

#include "tools/subagent.h"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <thread>

#include "core/context_manager.h"
#include "core/logger.hpp"
#include "tools/skill_manager.h"
#include "tools/tool_manager.h"

namespace nexus {

namespace {
/// Sweep old reply spills at runner construction (process-temp regime;
/// crashes can strand them). Files older than 24h go; fresh ones (a
/// live process's) stay.
void sweepStaleReplySpills() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto dir = fs::temp_directory_path();
  const auto now = fs::file_time_type::clock::now();
  const auto cutoff = now - std::chrono::hours(24);
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    const std::string name = e.path().filename().string();
    if (name.rfind("nexus-subagent-reply-", 0) != 0) continue;
    std::error_code tec;
    if (e.last_write_time(tec) < cutoff && !tec) fs::remove(e.path(), tec);
  }
}
}  // namespace

SubagentRunner::SubagentRunner(std::shared_ptr<ContextManager> ctx,
                               std::shared_ptr<SkillManager> skills,
                               LlamaConfig parentConfig,
                               std::string pluginLibDir)
    : ctx_(std::move(ctx)),
      skills_(std::move(skills)),
      parentConfig_(std::move(parentConfig)),
      pluginLibDir_(std::move(pluginLibDir)) {
  sweepStaleReplySpills();  // leak hygiene (crashed runs can strand spills)
}

int SubagentRunner::parentDepth() const {
  ContextManager::MemoryEntry e;
  if (ctx_ && ctx_->getMemory(session_, "subagent.depth", &e)) {
    try {
      return std::stoi(e.value);
    } catch (const std::exception&) {
      return 0;
    }
  }
  return 0;
}

std::string SubagentRunner::nextChildSession(std::string& error) {
  // Durable sequence per parent session (KV) so child session names are
  // stable across restarts; "main-sub-1" beats "sub-<uuid>" for an operator
  // reading the /session list.
  ContextManager::MemoryEntry e;
  long long seq = 1;
  if (ctx_->getMemory(session_, "subagent.seq", &e)) {
    try {
      seq = std::stoll(e.value) + 1;
    } catch (const std::exception&) {
      seq = 1;
    }
  }
  ctx_->setMemory(session_, "subagent.seq", std::to_string(seq));
  (void)error;
  return session_ + "-sub-" + std::to_string(seq);
}

std::string SubagentRunner::prepChildSession(int childDepth,
                                            long long& seeded,
                                            const std::string& tag,
                                            std::string& error) {
  // Durable seq-named child session (C2: round-unique), depth KV, and the
  // boundary history copy (C1: children inherit the parent's completed
  // turns — shared by run() and the P3 wave path).
  const std::string child = nextChildSession(error);
  if (child.empty()) return {};
  ctx_->touchSession(child);
  ctx_->setMemory(child, "subagent.depth", std::to_string(childDepth));
  const long long boundary = ctx_->lastUserPromptRowId(session_);
  seeded = 0;
  if (boundary > 0) {
    seeded = ctx_->copyHistoryToSession(session_, child, boundary);
    if (seeded < 0) {
      error = "history seed copy failed";
      return {};
    }
  }
  Logger::log("[subagent] child session " + child + " (" + tag +
                  ", depth " + std::to_string(childDepth) + ", seeded " +
                  std::to_string(seeded) + " rows)",
              Logger::INFO, "subagent");
  return child;
}

namespace {

/// Truncate to at most `maxChars` UTF-8 CODEPOINTS (M5: byte truncation
/// splits multibyte glyphs; the vendored TUI counts chars for exactly
/// this reason). Walks sequence lead bytes; stops before splitting one.
std::string truncateUtf8(const std::string& in, std::size_t maxChars) {
  std::size_t chars = 0;
  std::size_t cut = 0;
  while (cut < in.size() && chars < maxChars) {
    const unsigned char c = (unsigned char)in[cut];
    std::size_t len = 1;
    if ((c & 0xF8) == 0xF0) len = 4;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xE0) == 0xC0) len = 2;
    if (cut + len > in.size()) break;  // truncated tail: stop clean
    cut += len;
    ++chars;
  }
  return in.substr(0, cut);
}

/// Child outcome classification shared by run() (sync) and runParallel()
/// (P3): the sync path returns RAW "Error: ..." strings for some
/// failures and WRAPPED strict envelopes for others (HTTP/JSON/cap);
/// the async path wraps infra errors. Decode messages[0].message when
/// the body parses as an envelope, then check the terminal-failure
/// prefixes the engine emits (Error:/CURL error:/HTTP error:).
/// Decode the child's result for the PARENT-VISIBLE text: when the body
/// is a strict envelope, join ALL messages[].message entries (the
/// operator-readable content). Non-envelope bodies (raw errors, refusal
/// text) pass through unchanged. This is what rides into the tool
/// result — the raw envelope JSON never reaches the model or the UI.
std::string decodeChildResult(const std::string& body) {
  Json::CharReaderBuilder rb;
  std::unique_ptr<Json::CharReader> rd(rb.newCharReader());
  Json::Value env;
  if (!rd->parse(body.data(), body.data() + body.size(), &env, nullptr) ||
      !env.isObject() || !env["messages"].isArray())
    return body;  // not an envelope: raw text
  std::string joined;
  for (const auto& m : env["messages"]) {
    if (!m.isObject() || !m.isMember("message")) continue;
    const std::string text = m["message"].isString()
                                 ? m["message"].asString()
                                 : std::string();
    if (text.empty()) continue;
    if (!joined.empty()) joined += "\n\n";
    joined += text;
  }
  // Parsed as an envelope but no message text: return EMPTY (the
  // empty-output guard at the call sites renders the marker line).
  // Falling back to the raw JSON here would leak the envelope back into
  // the model (the exact bug the decode exists to prevent).
  return joined;
}

/// The engine backfills empty finals with "(no response)" (llama_client
/// empty-reply fallback) — the subagent layer treats that as the empty
/// case and renders the spec's explicit guard instead.
bool decodedReplyIsEmpty(const std::string& decoded) {
  return decoded.empty() || decoded == "(no response)";
}

/// Bound the child's decoded reply to 64KiB (32KiB head + 32KiB tail —
/// opencode's head+tail shape: single caps lose the tail, and the tail is
/// where conclusions live). On truncation, spill the FULL reply to a
/// process-temp file and insert the marker line in-band; `spillPathOut`
/// is empty on the no-truncation path. Spill files live in the process
/// temp regime (caller never unlinks — tmp sweep owns them).
std::string boundedReplyWithSpill(const std::string& full,
                                  std::string* spillPathOut) {
  constexpr std::size_t kReplyBound = 64 * 1024;
  if (full.size() <= kReplyBound) return full;
  const std::size_t half = kReplyBound / 2;
  static std::atomic<int> seq{0};
  const std::string path =
      (std::filesystem::temp_directory_path() /
       ("nexus-subagent-reply-" + std::to_string(::getpid()) + "-" +
        std::to_string(seq.fetch_add(1)) + ".txt"))
          .string();
  {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.good()) {
      // Spill failure degrades to the bounded text without a path.
      if (spillPathOut) spillPathOut->clear();
      return full.substr(0, half) +
             "\n[subagent reply truncated; spill write failed]\n" +
             full.substr(full.size() - half);
    }
    f << full;
  }
  if (spillPathOut) *spillPathOut = path;
  return full.substr(0, half) + "\n[subagent reply truncated; full reply: " +
         path + "]\n" + full.substr(full.size() - half);
}

bool childOutcomeOk(const std::string& body, std::string* msgOut) {
  std::string msg = body;
  Json::CharReaderBuilder rb;
  std::unique_ptr<Json::CharReader> rd(rb.newCharReader());
  Json::Value env;
  if (rd->parse(body.data(), body.data() + body.size(), &env, nullptr) &&
      env.isObject() && env["messages"].isArray() &&
      env["messages"].size() > 0) {
    msg = env["messages"][0].get("message", "").asString();
  }
  if (msgOut) *msgOut = msg;
  const bool failed =
      msg.empty() || msg.rfind("Error: ", 0) == 0 ||
      msg.rfind("CURL error", 0) == 0 || msg.rfind("HTTP error", 0) == 0;
  return !failed;
}

}  // namespace

std::string SubagentRunner::run(const std::string& description,
                                const std::string& prompt,
                                const std::string& modelOverride,
                                std::string& error) {
  if (!ctx_) {
    error = "no context store";
    return {};
  }
  if (session_.empty()) {
    error = "no active session";
    return {};
  }
  if (prompt.empty()) {
    error = "empty prompt";
    return {};
  }

  // --- depth gate (dsh assertSubagentMaxDepth / resolveChildDepth) ------
  const int childDepth = parentDepth() + 1;
  if (childDepth > maxDepth_) {
    error = "subagent delegation depth exceeded (max " +
            std::to_string(maxDepth_) + ")";
    return {};
  }

  // --- child session + history seed (fork provider parity) --------------
  long long seeded = 0;
  const std::string child =
      prepChildSession(childDepth, seeded, "run", error);
  if (child.empty()) return {};
  Logger::log("[subagent] child session " + child + " (depth " +
              std::to_string(childDepth) + ", seeded " +
              std::to_string(seeded) + " rows, model '" +
              (modelOverride.empty() ? parentConfig_.model : modelOverride) +
              "')", Logger::INFO, "subagent");

  // --- child tool set: builtins minus the tools that would entangle the
  //     child with the parent's actor state (see subagent.h).
  // Child registry loads the CHILD manifest (tools/child-tools.json — the
  // single-path rule holds for children): the built-in set minus the
  // parent-entangling tools (see subagent.h).
  auto childTools = std::make_shared<ToolManager>();
  childTools->setContextManager(ctx_);
  childTools->setSkillManager(skills_);
  childTools->setJobRegistry(nullptr);
  childTools->setPluginLibDir(pluginLibDir_);
  {
    const std::string childManifest = pluginLibDir_ + "/../child-tools.json";
    auto rep = childTools->loadFromFile(childManifest, /*force=*/true);
    Logger::log("[subagent] child tools: " +
                    std::to_string(rep.loadedNames.size()) +
                    "/" + std::to_string(rep.totalAttempted) +
                    " from " + childManifest,
                Logger::INFO, "subagent");
  }

  // --- child engine: synchronous generate() drives the bounded tool loop
  //     (MAX_TOOL_ITERATIONS inside generate()); no mailbox, no threads.
  LlamaClient childClient;
  LlamaConfig cfg = parentConfig_;
  if (!modelOverride.empty()) cfg.model = modelOverride;
  childClient.init(cfg);
  childClient.loadSchema("schemas/default.json");
  childClient.applySchema("default");
  childClient.setContextManager(ctx_);
  childClient.setToolManager(childTools);
  childClient.setSessionId(child);
  if (systemPromptProvider_)
    childClient.setSystemPrompt(systemPromptProvider_());
  if (toolEventForwarder_)
    childClient.setToolEventSink(toolEventForwarder_);
  // stream/reply sinks stay unset: the child streams nowhere (the parent
  // sees one final result).

  std::string result = childClient.generate(prompt);
  if (result.empty()) {
    error = "child produced no output";
    return {};
  }
  {
    std::string msg;
    if (!childOutcomeOk(result, &msg)) {
      // I3 parity with runParallel: wrapped envelopes (HTTP/cap errors)
      // surface as failures here too — the raw-prefix check missed them.
      error = msg.empty() ? std::string("child produced no output")
                          : "child engine failed: " + msg;
      return {};
    }
  }
  Logger::log("[subagent] child " + child + " finished (" +
              std::to_string(result.size()) + " chars)",
              Logger::INFO, "subagent");

  // Tool result: the DECODED message text (raw envelope JSON never
  // reaches the model — it echoes it and the operator can't read it),
  // bounded 64KiB head+tail with an in-band spill path on truncation,
  // and the explicit empty-output guard when the child said nothing.
  const std::string decoded = decodeChildResult(result);
  std::string spill;
  std::string body = boundedReplyWithSpill(decoded, &spill);
  if (decodedReplyIsEmpty(decoded))
    body = "(subagent returned no output)";
  return "Subagent '" + description + "' completed.\n\n" + body;
}


// === P3 parallel children ====================================================
//
// One union pump over externally-driven child instances (see
// LlamaClient's external-drive API): waves of maxParallel_, zero new
// threads, no mailbox admission. The caller (the engine's tool round)
// blocks for the whole call — same posture as the sequential run().

namespace {

/// Build one child engine + begin its turn (the run() construction path,
/// parameterized). Returns null + `error` on infrastructure failure.
std::unique_ptr<LlamaClient> beginChild(
    SubagentRunner::ChildRequest req, const LlamaConfig& parentConfig,
    const std::shared_ptr<ContextManager>& ctx,
    const std::shared_ptr<SkillManager>& skills,
    const std::string& pluginLibDir,
    const std::function<std::string()>& systemPromptProvider,
    const std::function<void(const LlamaClient::ToolEvent&)>& forwarder,
    const std::string& childSession, std::string* error) {
  // Session prep (touch/seq/depth/history copy) happened in
  // prepChildSession — the caller owns it (C1/C2 fix).

  auto childTools = std::make_shared<ToolManager>();
  childTools->setContextManager(ctx);
  childTools->setSkillManager(skills);
  childTools->setJobRegistry(nullptr);
  childTools->setPluginLibDir(pluginLibDir);
  childTools->loadFromFile(pluginLibDir + "/../child-tools.json",
                          /*force=*/true);

  auto client = std::make_unique<LlamaClient>();
  LlamaConfig cfg = parentConfig;
  if (!req.testApiUrl.empty()) cfg.apiUrl = req.testApiUrl;
  client->init(cfg);
  client->loadSchema("schemas/default.json");
  client->applySchema("default");
  client->setContextManager(ctx);
  client->setToolManager(childTools);
  client->setSessionId(childSession);
  if (systemPromptProvider) client->setSystemPrompt(systemPromptProvider());
  if (forwarder) {
    // Attribution prefix (spec: "[<desc ~24>]" on the existing gutter row
    // shape — no new widget): interleaved parallel children stay readable.
    std::string tag = truncateUtf8(req.description, 24);
    client->setToolEventSink([forwarder, tag](const LlamaClient::ToolEvent& ev) {
      LlamaClient::ToolEvent e2 = ev;
      e2.name = "[" + tag + "] " + ev.name;
      forwarder(e2);
    });
  }
  if (!client->beginTurn(req.prompt)) {
    if (error) *error = "child turn could not begin";
    return nullptr;
  }
  return client;
}

}  // namespace

std::vector<SubagentRunner::ChildResult> SubagentRunner::runParallel(
    std::vector<ChildRequest> children, const std::atomic<bool>& cancel) {
  std::vector<ChildResult> out;
  if (children.empty()) return out;
  const int childDepth = parentDepth() + 1;

  // Depth refusal for every child, no dispatch.
  if (childDepth > maxDepth_) {
    for (const auto& c : children) {
      ChildResult r;
      r.callId = c.callId;
      r.body = "Error: subagent delegation depth exceeded (max " +
               std::to_string(maxDepth_) + ")";
      out.push_back(std::move(r));
    }
    return out;
  }
  // Infrastructure guard (run() parity): no ctx/session = every child
  // errors without dispatch.
  if (!ctx_ || session_.empty()) {
    for (const auto& c : children) {
      ChildResult r;
      r.callId = c.callId;
      r.body = "Error: no active session";
      out.push_back(std::move(r));
    }
    return out;
  }
  // Pre-cancelled: refuse all without any network work.
  if (cancel.load()) {
    for (const auto& c : children) {
      ChildResult r;
      r.callId = c.callId;
      r.body = "Error: cancelled by operator";
      out.push_back(std::move(r));
    }
    return out;
  }

  // Wave loop: ceil(N / maxParallel_) waves of bounded concurrency.
  // Results carry their request index (M2) so the final sort is TRUE
  // request order, not callId lexicographic.
  std::size_t next = 0;
  std::map<std::string, std::size_t> requestOrder;
  for (std::size_t i = 0; i < children.size(); ++i)
    requestOrder[children[i].callId] = i;
  while (next < children.size()) {
    const std::size_t waveEnd =
        std::min(children.size(), next + (std::size_t)maxParallel_);
    // Begin the wave.
    struct LiveChild {
      ChildRequest req;
      std::unique_ptr<LlamaClient> client;
      std::string childSession;
      bool done = false;
    };
    std::vector<LiveChild> wave;
    for (std::size_t i = next; i < waveEnd; ++i) {
      std::string err;
      long long seeded = 0;
      // C1+C2: the SAME session prep as run() — durable seq name +
      // boundary history copy (parallel children inherit the parent's
      // completed turns like sequential ones always did).
      const std::string childSession =
          prepChildSession(childDepth, seeded, "parallel", err);
      if (childSession.empty()) {
        ChildResult r;
        r.callId = children[i].callId;
        r.body = "Error: " + err;
        out.push_back(std::move(r));
        continue;
      }
      auto client = beginChild(children[i], parentConfig_, ctx_, skills_,
                               pluginLibDir_, systemPromptProvider_,
                               toolEventForwarder_, childSession, &err);
      LiveChild lc;
      lc.req = children[i];
      lc.childSession = childSession;
      lc.client = std::move(client);
      if (!lc.client) {
        ChildResult r;
        r.callId = lc.req.callId;
        r.body = "Error: " + err;
        out.push_back(std::move(r));
      }
      wave.push_back(std::move(lc));
    }
    next = waveEnd;

    // M6: kick the wave immediately — before the first wait, the
    // BuildingBody requests are un-kicked (collectWaitFds returns 0,
    // nextDeadlineMs -1) and the pump would sleep the full 250ms
    // cadence before any request fires.
    for (auto& lc : wave)
      if (lc.client && !lc.done) lc.client->pumpActiveTurn();

    // Union pump until every live child finishes (or cancel fires).
    for (;;) {
      if (cancel.load()) {
        for (auto& lc : wave) {
          if (lc.done || !lc.client) continue;
          ChildResult r;
          r.callId = lc.req.callId;
          r.body = "Error: cancelled by operator";
          out.push_back(std::move(r));
          lc.done = true;
        }
        break;
      }
      bool anyLive = false;
      for (auto& lc : wave)
        if (lc.client && !lc.done) anyLive = true;
      if (!anyLive) break;

      pollfd fds[64];
      int n = 0;
      int timeout = 250;  // safety cadence; real wakes are fd/deadline
      for (auto& lc : wave) {
        if (!lc.client || lc.done) continue;
        n += lc.client->collectWaitFds(fds + n, 64 - n);
      }
      long long minDl = -1;
      for (auto& lc : wave) {
        if (!lc.client || lc.done) continue;
        const long long d = lc.client->nextDeadlineMs();
        if (d >= 0 && (minDl < 0 || d < minDl)) minDl = d;
      }
      if (minDl >= 0 && minDl < timeout) timeout = (int)minDl;
      if (n > 0) {
        const int rc = poll(fds, n, timeout);
        (void)rc;
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
      }
      // Pump every child with activity or an expired deadline — the
      // pump itself is the state machine drive; an extra pump after a
      // spurious poll wake is harmless (non-blocking).
      for (auto& lc : wave) {
        if (!lc.client || lc.done) continue;
        if (!lc.client->pumpActiveTurn()) {
          // Turn finished: capture the result.
          const std::string body = lc.client->takeTurnResult();
          const auto usage = lc.client->usageTotals();
          ChildResult r;
          r.callId = lc.req.callId;
          // ok parity with run(): infra failures surface as
          // "Error: ..."-prefixed strings; the strict envelope (a
          // non-Error body) is a successful child.
          // The async path WRAPS infra errors in the strict envelope
          // (the sync path returns raw "Error: ..." strings) — extract
          // messages[0].message and check its prefix either way.
          std::string msg;
          r.ok = childOutcomeOk(body, &msg);
          std::string decoded = r.ok ? decodeChildResult(body)
                                     : std::string();
          std::string spill;
          std::string payload = r.ok
                                    ? boundedReplyWithSpill(decoded, &spill)
                                    : std::string();
          if (r.ok && decodedReplyIsEmpty(decoded))
            payload = "(subagent returned no output)";
          r.body = r.ok
              ? "Subagent '" + lc.req.description + "' completed. " +
                    lc.req.description + " · " +
                    std::to_string(usage.inputTokens) + " tok in / " +
                    std::to_string(usage.outputTokens) + " tok out" +
                    std::string("\n\n") + payload
              : (msg.empty() ? "Error: child produced no output" : msg);
          r.tokensIn = usage.inputTokens;
          r.tokensOut = usage.outputTokens;
          out.push_back(std::move(r));
          lc.done = true;
        }
      }
    }
  }
  for (auto& r : out) {
    auto it = requestOrder.find(r.callId);
    r.order = it != requestOrder.end() ? it->second : out.size();
  }
  std::sort(out.begin(), out.end(),
            [](const ChildResult& a, const ChildResult& b) {
              return a.order < b.order;
            });
  return out;
}

}  // namespace nexus

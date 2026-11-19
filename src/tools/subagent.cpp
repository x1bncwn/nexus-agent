// subagent.cpp — see subagent.h for the port contract. Worker-thread-only.

#include "tools/subagent.h"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <thread>

#include "core/context_manager.h"
#include "core/seed_snapshot.h"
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

/// THE SEED'S FACT BUDGET ✓ — the tokens the child's seed may carry ✓.
///
/// The child inherits the parent's WINDOW ✓ (the same model ✓), so the
/// seed must be a FOCUSED set ✓ — the facts the child's task actually
/// needs ✓ (the similarity selection ✓), not the parent's whole memory ✓.
/// 1024 tokens ✓ — a FOCUSED slice ✓ (the request's memory block budget is
/// 16384 ✓ — nexus::kMemoryInjectionTokenBudget ✓ — so the seed is a small
/// share ✓ of it ✓): enough for a dozen facts ✓, small enough that the seed
/// never crowds out the task ✓.
constexpr long long kSeedTokenBudget = 1024;
}  // namespace

void SubagentRunner::wireChildEventLaneTo(
    LlamaClient& childClient, const std::string& childSession,
    const std::string& description, bool background,
    const std::function<void(const ChildEvent&)>& sink) {
  if (!sink) return;
  LlamaClient::StreamSink stream;
  stream.onReasoning = [sink, childSession, description, background](
                           const std::string& delta) {
    ChildEvent ev;
    ev.kind = ChildEvent::Kind::Reason;
    ev.childSession = childSession;
    ev.description = description;
    ev.background = background;
    ev.text = delta;
    sink(ev);
  };
  stream.onText = [sink, childSession, description, background](
                      const std::string& delta) {
    ChildEvent ev;
    ev.kind = ChildEvent::Kind::Text;
    ev.childSession = childSession;
    ev.description = description;
    ev.background = background;
    ev.text = delta;
    sink(ev);
  };
  childClient.setStreamSink(std::move(stream));
}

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

SubagentRunner::SeedHandoff SubagentRunner::buildSeed(
    const std::string& task) const {
  SeedHandoff handoff;
  handoff.formatId = nexus::kSeedFormatId;
  if (!ctx_) return handoff;

  // THE FACTS ✓ — the parent's distilled records ✓, selected by SIMILARITY
  // to the child's task ✓ (not by recency ✓). The global scope ("main")
  // holds them ✓ — the distilled facts are the PROJECT's ✓, so they outlive
  // the session that learned them ✓.
  std::vector<nexus::SeedEntry> entries;
  if (!task.empty()) {
    // The seed's fact budget ✓ — the child's context is the parent's
    // window ✓, so the seed must be a FOCUSED set ✓ (the caps in
    // seed_snapshot.h hold the canonical form ✓; this bounds the shipped
    // text ✓).
    const auto records = ctx_->selectRecords("main", task, kSeedTokenBudget);
    for (const auto& r : records) {
      nexus::SeedEntry e;
      e.id = r.id;
      e.fact = r.fact;
      e.confidence = r.confidence;
      e.provenance = r.provenance;
      entries.push_back(std::move(e));
    }
  }

  // THE CHECKPOINT ✓ — the parent's fold-based compaction summary ✓ (the
  // legacy `compactions` table is a Phase-1 artifact ✓).
  std::string checkpoint;
  ctx_->latestCheckpointSummary(session_, checkpoint);

  const auto snapshot = nexus::buildSeedSnapshot(entries, checkpoint,
                                                  session_);
  handoff.text = nexus::seedPromptText(snapshot);
  handoff.digest = snapshot.digest;
  handoff.ledger = nexus::seedLedgerJson(snapshot);
  handoff.entries = (int)snapshot.entries.size();
  // The checkpoint's presence is part of the handoff's IDENTITY ✓ — it
  // rides the seed event's descriptor ✓ (structured ✓).
  handoff.hasCheckpoint = !checkpoint.empty();
  return handoff;
}

std::string SubagentRunner::prepChildSession(int childDepth,
                                            long long& seeded,
                                            const std::string& tag,
                                            const std::string& task,
                                            std::string& error) {
  // Durable seq-named child session (C2: round-unique), depth KV, and the
  // SEED HANDOFF (the spec §6 ✓): the child receives the parent's distilled
  // facts + the checkpoint summary ✓ — a canonical, hash-committed snapshot
  // ✓ — NOT a raw copy of the parent's history ✓ (shared by run() and the
  // P3 wave path ✓).
  const std::string child = nextChildSession(error);
  if (child.empty()) return {};
  ctx_->touchSession(child);
  ctx_->setMemory(child, "subagent.depth", std::to_string(childDepth));

  // THE SYSTEM NODE COMES FIRST (2026-11-19 — the single child path): the
  // child's first SURFACE event is system/message ✓ — the compaction's
  // node-0 invariant ✓ (the system prompt is the STABLE PREFIX ✓ — never
  // inside a replaced range ✓ — the selector assumes it at index 0 ✓).
  // The seed follows it ✓ (the seed is the child's first USER message ✓).
  //
  // The event records the session's system prompt ✓ (the wire still ships
  // the request-time composed prompt ✓ — the same rule the engine's own
  // session prep follows ✓).
  if (!ctx_->hasEventType(child, "system/message")) {
    Json::Value s;
    s["role"] = "system";
    s["message"]["content"] =
        systemPromptProvider_ ? systemPromptProvider_() : std::string();
    Json::StreamWriterBuilder swb;
    swb["indentation"] = "";
    ctx_->appendEvent(child, "system/message",
                      nexus::surfacePayload(Json::writeString(swb, s)));
  }

  const SeedHandoff seed = buildSeed(task);
  seeded = seed.entries;
  if (!seed.text.empty()) {
    // THE SEED ENTERS THE CHILD'S CONTEXT ✓ — as the child's first surface
    // message ✓ (the child's client folds its own log ✓, so the seed rides
    // the child's context ✓ — ahead of its task ✓).
    Json::Value u;
    u["role"] = "user";
    u["message"]["content"] = seed.text;
    // THE HANDOFF'S DESCRIPTOR (2026-11-19 — the single child path): the
    // seed's identity rides the event as STRUCTURED data ✓ — the format
    // id ✓, the fact count ✓, the checkpoint flag ✓, the digest ✓ — so
    // the projection can lift it ✓ and the request-shape log can report
    // it ✓ WITHOUT matching the message's text ✓.
    u["seed"]["format"] = seed.formatId;
    u["seed"]["facts"] = (Json::Int64)seed.entries;
    u["seed"]["checkpoint"] = seed.hasCheckpoint;
    u["seed"]["digest"] = seed.digest;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    ctx_->appendEvent(child, "user/message",
                      nexus::surfacePayload(Json::writeString(wb, u)));
  }
  // THE COMMITMENT ✓ — recorded in the child's session ✓ (the spec ✓): the
  // format id ✓, the digest ✓, and the ledger of what was consumed ✓.
  ctx_->setMemory(child, "seed.format", seed.formatId);
  ctx_->setMemory(child, "seed.digest", seed.digest);
  ctx_->setMemory(child, "seed.ledger", seed.ledger);

  Logger::log("[subagent] child session " + child + " (" + tag +
                  ", depth " + std::to_string(childDepth) + ", seed " +
                  std::to_string(seed.entries) + " record(s), digest " +
                  seed.digest.substr(0, 12) + ")",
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

/// THE CHILD'S TOOL-EVENT WIRING (2026-11-14) — ONE rule, three paths ✓.
///
/// The child's tool events belong to the CHILD'S LANE ✓ (the lane is the
/// child's own view ✓): the parent's inline rows painted the SAME work a
/// second time ✓ ("subagent output still displaying in main display" ✓).
/// The parent's forwarder is the FALLBACK ✓ — only when there is no lane
/// at all ✓.
///
/// The three callers differ in how they DRIVE the child ✓ (the sync
/// `generate` ✓ vs the async `beginTurn` ✓) — so the wiring lives here ✓
/// rather than being copied into each ✓.
void wireChildToolEvents(
    LlamaClient& client, const std::string& childSession,
    const std::string& description, bool background,
    const std::function<void(const SubagentRunner::ChildEvent&)>& childSink,
    const std::function<void(const LlamaClient::ToolEvent&)>& forwarder) {
  if (!childSink) {
    // THE FALLBACK (no lane ✓): the parent's inline rows ✓ — they carry
    // the attribution tag ✓ (interleaved parallel children stay readable
    // ✓ — the tag's whole purpose ✓).
    if (forwarder) {
      const std::string tag = truncateUtf8(description, 24);
      client.setToolEventSink(
          [forwarder, tag](const LlamaClient::ToolEvent& ev) {
            LlamaClient::ToolEvent e2 = ev;
            e2.name = "[" + tag + "] " + ev.name;
            forwarder(e2);
          });
    }
    return;
  }
  client.setToolEventSink(
      [childSink, childSession, description,
       background](const LlamaClient::ToolEvent& ev) {
        SubagentRunner::ChildEvent ce;
        ce.kind = ev.start ? SubagentRunner::ChildEvent::Kind::ToolStart
                           : SubagentRunner::ChildEvent::Kind::ToolEnd;
        ce.childSession = childSession;
        ce.description = description;
        ce.background = background;
        ce.tool = ev;  // the RAW event — the child's own buffer paints it
                       // as its native tool row ✓
        childSink(ce);
      });
  SubagentRunner::wireChildEventLaneTo(client, childSession, description,
                                        background, childSink);
}

bool childOutcomeOk(const std::string& body, std::string* msgOut) {  std::string msg = body;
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
      prepChildSession(childDepth, seeded, "run", prompt, error);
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
  /// The child's gate: the SAME gated tools as the parent's, but the
  /// VERDICT comes from the parent's channel (the operator is asked in
  /// the parent session — opencode's contract).
  if (!gatedTools_.empty()) childTools->setGatedTools(gatedTools_);
  if (permissionForwarder_) {
    childTools->setPermissionHandler(
        [fn = permissionForwarder_, child, description](
            const std::string& toolName, const Json::Value& args) {
          return fn(toolName, args, child, description);
        });
  }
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
  // The override must reach the PROVIDER POOL — the wire takes the model
  // from the picked provider, not from the flat config field (2026-11-15).
  applySubagentModelOverride(cfg, modelOverride);
  childClient.init(cfg);
  childClient.loadSchema("schemas/default.json");
  childClient.applySchema("default");
  childClient.setContextManager(ctx_);
  childClient.setToolManager(childTools);
  childClient.setSessionId(child);
  if (systemPromptProvider_)
    childClient.setSystemPrompt(systemPromptProvider_());
  // The child's tool events go to the CHILD'S LANE ONLY ✓ (one rule ✓ —
  // wireChildToolEvents ✓ — the lane is the child's own view ✓; the
  // parent's transcript shows the parent's own "● subagent(desc)" row ✓
  // and the background child's "↳ subagent(desc) — running" affordance
  // row ✓).
  wireChildToolEvents(childClient, child, description,
                      /*background=*/false, childEventSink_,
                      toolEventForwarder_);
  // The reply sink stays unset: the final body returns through the tool
  // result; the lane carries the streaming half.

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
  if (childEventSink_) {
    ChildEvent settled;
    settled.kind = ChildEvent::Kind::Settled;
    settled.childSession = child;
    settled.description = description;
    settled.text = body;
    childEventSink_(settled);
  }
  return "Subagent '" + description + "' completed.\n\n" + body;
}


/// P3 parallel children: the union-pump engine over externally-driven
/// child instances (see LlamaClient's external-drive API).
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
    const std::function<void(const SubagentRunner::ChildEvent&)>& childSink,
    const SubagentRunner::PermissionFn& permissionForwarder,
    const std::vector<std::string>& gatedTools,
    const std::string& childSession, std::string* error) {
  // Session prep (touch/seq/depth/history copy) happened in
  // prepChildSession — the caller owns it (C1/C2 fix).

  auto childTools = std::make_shared<ToolManager>();
  childTools->setContextManager(ctx);
  childTools->setSkillManager(skills);
  childTools->setJobRegistry(nullptr);
  childTools->setPluginLibDir(pluginLibDir);
  /// The child's gate: the parent's gated-tool list, with the VERDICT
  /// coming from the parent's channel (the operator is asked in the
  /// parent session — opencode's contract).
  if (!gatedTools.empty()) childTools->setGatedTools(gatedTools);
  if (permissionForwarder) {
    const std::string description = req.description;
    childTools->setPermissionHandler(
        [fn = permissionForwarder, childSession, description](
            const std::string& toolName, const Json::Value& args) {
          return fn(toolName, args, childSession, description);
        });
  }
  childTools->loadFromFile(pluginLibDir + "/../child-tools.json",
                          /*force=*/true);

  auto client = std::make_unique<LlamaClient>();
  LlamaConfig cfg = parentConfig;
  // The override must reach the PROVIDER POOL — the wire takes the model
  // from the picked provider, not from the flat config field (2026-11-15).
  applySubagentModelOverride(cfg, req.model);
  if (!req.testApiUrl.empty()) cfg.apiUrl = req.testApiUrl;
  client->init(cfg);
  client->loadSchema("schemas/default.json");
  client->applySchema("default");
  client->setContextManager(ctx);
  client->setToolManager(childTools);
  client->setSessionId(childSession);
  if (systemPromptProvider) client->setSystemPrompt(systemPromptProvider());
  if (forwarder || childSink) {
    // ONE WIRING ✓ (2026-11-14): the child's tool events go to the lane ✓
    // (the parent's inline rows showed the same work twice ✓).
    wireChildToolEvents(*client, childSession, req.description,
                        req.background, childSink, forwarder);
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
          prepChildSession(childDepth, seeded, "parallel", children[i].prompt, err);
      if (childSession.empty()) {
        ChildResult r;
        r.callId = children[i].callId;
        r.body = "Error: " + err;
        out.push_back(std::move(r));
        continue;
      }
      auto client = beginChild(children[i], parentConfig_, ctx_, skills_,
                               pluginLibDir_, systemPromptProvider_,
                               toolEventForwarder_, childEventSink_,
                               permissionForwarder_, gatedTools_,
                               childSession, &err);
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
          if (childEventSink_) {
            ChildEvent settled;
            settled.kind = ChildEvent::Kind::Settled;
            settled.childSession = lc.childSession;
            settled.text = payload;
            childEventSink_(settled);
          }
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

std::string SubagentRunner::runBackground(std::vector<ChildRequest> children,
                                         std::string& error) {
  if (children.empty()) return "background: no children requested";
  const int childDepth = parentDepth() + 1;
  if (childDepth > maxDepth_) {
    error = "subagent delegation depth exceeded (max " +
            std::to_string(maxDepth_) + ")";
    return {};
  }
  if (!ctx_ || session_.empty()) {
    error = "no active session";
    return {};
  }
  backgroundCancelReason_.clear();
  std::string ids;
  for (auto& c : children) {
    std::string err;
    long long seeded = 0;
    const std::string childSession =
        prepChildSession(childDepth, seeded, "bg", c.prompt, err);
    if (childSession.empty()) {
      error = err;
      return {};
    }
    BackgroundChild bc;
    bc.req = c;
    bc.childSession = childSession;
    background_.push_back(std::move(bc));
    if (!ids.empty()) ids += ", ";
    ids += c.description + " (" + childSession + ")";
  }
  Logger::log("[subagent] background: " + std::to_string(children.size()) +
                  " child(ren) registered: " + ids,
              Logger::INFO, "subagent");
  return "background: " + std::to_string(children.size()) +
         " subagent(s) launched — " + ids +
         ". You will be notified automatically when each finishes; the "
         "notice carries its result. Do NOT poll or sleep — work on "
         "non-overlapping tasks or briefly say what you launched and "
         "end the turn.";
}

void SubagentRunner::pumpBackground() {
  if (background_.empty()) return;
  const bool cancelled = !backgroundCancelReason_.empty();

  // Promote queued children into free lanes (maxParallel_ live bound).
  if (!cancelled) {
    int live = 0;
    for (const auto& bc : background_)
      if (!bc.done && bc.client) ++live;
    for (auto& bc : background_) {
      if (live >= maxParallel_) break;
      if (bc.done || bc.client) continue;
      std::string err;
      auto client = beginChild(bc.req, parentConfig_, ctx_, skills_,
                               pluginLibDir_, systemPromptProvider_,
                               toolEventForwarder_, childEventSink_,
                               permissionForwarder_, gatedTools_,
                               bc.childSession, &err);
      if (client) {
        bc.client = std::move(client);
        ++live;
      } else {
        Logger::log("[subagent] background promote failed: " + err,
                    Logger::WARN, "subagent");
        bc.done = true;
        if (settleSink_)
          settleSink_("[subagent failed: " + bc.req.description + "]\n" + err);
      }
    }
  }

  for (auto& bc : background_) {
    if (bc.done) continue;
    if (bc.cancelRequested) {
      // The operator interrupted THIS child (the picker's ctrl+d): tear
      // the client down and settle it as cancelled (the notice rides the
      // settle sink — the parent learns the child stopped).
      bc.client.reset();
      bc.done = true;
      if (settleSink_)
        settleSink_("[subagent cancelled: " + bc.req.description + "] " +
                    bc.cancelReason);
      continue;
    }
    if (cancelled) {
      bc.client.reset();  // teardown aborts the in-flight turn; queued
                          // children never start
      bc.done = true;
      if (settleSink_)
        settleSink_("[subagent cancelled: " + bc.req.description + "] " +
                    backgroundCancelReason_);
      continue;
    }
    if (!bc.client) continue;  // queued: waiting for a free lane
    if (!bc.client->pumpActiveTurn()) {
      const std::string body = bc.client->takeTurnResult();
      bc.done = true;
      std::string msg;
      const bool ok = childOutcomeOk(body, &msg);
      std::string decoded = ok ? decodeChildResult(body) : std::string();
      std::string spill;
      std::string payload =
          ok ? boundedReplyWithSpill(decoded, &spill) : std::string();
      if (ok && decodedReplyIsEmpty(decoded))
        payload = "(subagent returned no output)";
      if (childEventSink_) {
        ChildEvent settled;
        settled.kind = ChildEvent::Kind::Settled;
        settled.childSession = bc.childSession;
        settled.description = bc.req.description;
        settled.background = bc.req.background;
        settled.text = payload;
        childEventSink_(settled);
      }
      if (settleSink_) {
        settleSink_(!ok
                        ? "[subagent failed: " + bc.req.description + "]\n" +
                              (msg.empty() ? body : msg)
                        : "[subagent settled: " + bc.req.description + "]\n" +
                              payload);
      }
      bc.client.reset();
    }
  }
  if (cancelled || background_.empty()) return;
  // Drop finished entries once nothing references them (the registry is
  // small; the sweep keeps hasBackground() honest).
  background_.erase(
      std::remove_if(background_.begin(), background_.end(),
                     [](const BackgroundChild& bc) { return bc.done; }),
      background_.end());
}

bool SubagentRunner::hasBackground() const {
  for (const auto& bc : background_)
    if (!bc.done) return true;
  return false;
}

void SubagentRunner::cancelAllBackground(const std::string& reason) {
  if (backgroundCancelReason_.empty() && hasBackground())
    backgroundCancelReason_ = reason;
}

bool SubagentRunner::cancelBackgroundChild(const std::string& childSession,
                                           const std::string& reason) {
  for (auto& bc : background_) {
    if (bc.done || bc.childSession != childSession) continue;
    bc.cancelRequested = true;
    bc.cancelReason = reason;
    return true;
  }
  return false;
}

void SubagentRunner::collectBackgroundFds(std::vector<int>& out) {
  for (auto& bc : background_) {
    if (bc.done || !bc.client) continue;
    pollfd fds[64];
    const int n = bc.client->collectWaitFds(fds, 64);
    for (int i = 0; i < n; ++i) out.push_back(fds[i].fd);
  }
}

long long SubagentRunner::backgroundDeadlineMs() {
  long long minDl = -1;
  for (auto& bc : background_) {
    if (bc.done || !bc.client) continue;
    const long long d = bc.client->nextDeadlineMs();
    if (d >= 0 && (minDl < 0 || d < minDl)) minDl = d;
  }
  return minDl < 0 ? 0 : minDl;
}

}  // namespace nexus

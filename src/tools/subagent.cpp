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
#include "core/tool_output.h"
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

/// Chain the runner's OWN status tap onto the child's event sink: the
/// UI's lane sees the event AND the runner accumulates the bounded
/// progress tail (the status view must not depend on the UI thread).
std::function<void(const SubagentRunner::ChildEvent&)>
chainStatusTap(
    const std::function<void(const SubagentRunner::ChildEvent&)>& sink,
    const std::function<void(const SubagentRunner::ChildEvent&)>& tap) {
  if (!tap) return sink;
  return [sink, tap](const SubagentRunner::ChildEvent& ev) {
    tap(ev);
    if (sink) sink(ev);
  };
}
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
                                            const std::string& description,
                                            std::string& error) {
  // Durable seq-named child session (C2: round-unique), depth KV, and the
  // SEED HANDOFF (the spec §6 ✓): the child receives the parent's distilled
  // facts + the checkpoint summary ✓ — a canonical, hash-committed snapshot
  // ✓ — NOT a raw copy of the parent's history ✓ (shared by run() and the
  // P3 wave path ✓).
  const std::string child = nextChildSession(error);
  if (child.empty()) return {};
  // THE UNIFIED REGISTRATION HOOK ✓ (2026-12-08) — this is the ONE place a
  // child session id is minted ✓, so EVERY dispatch path (sequential ✓,
  // parallel wave ✓, background ✓) lands in the status registry ✓. A scan
  // of the engine's background registry alone would MISS the foreground
  // and parallel children ✓ (they never enter it ✓).
  registerStatus(child, description, tag, tag == "bg");
  // THE QUEUED-INTERVAL GUARD (2026-12-10) — an exception in the session
  // prep (the seed handoff, the event writes) must not leave the row
  // "queued" forever ✓. The caller's guard takes over at the hand-off ✓.
  StatusGuard prepGuard(*this, child);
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
    rapidjson::Document s;
    s.SetObject();
    auto& alloc = s.GetAllocator();
    s.AddMember("role", makeString("system", alloc), alloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember(
          "content",
          makeString(systemPromptProvider_ ? systemPromptProvider_()
                                           : std::string(),
                     alloc),
          alloc);
      s.AddMember("message", msg, alloc);
    }
    ctx_->appendEvent(child, "system/message",
                      nexus::surfacePayload(serializeJson(s)));
  }

  const SeedHandoff seed = buildSeed(task);
  seeded = seed.entries;
  if (!seed.text.empty()) {
    // THE SEED ENTERS THE CHILD'S CONTEXT ✓ — as the child's first surface
    // message ✓ (the child's client folds its own log ✓, so the seed rides
    // the child's context ✓ — ahead of its task ✓).
    rapidjson::Document u;
    u.SetObject();
    auto& alloc = u.GetAllocator();
    u.AddMember("role", makeString("user", alloc), alloc);
    {
      rapidjson::Value msg(rapidjson::kObjectType);
      msg.AddMember("content", makeString(seed.text, alloc), alloc);
      u.AddMember("message", msg, alloc);
    }
    // THE HANDOFF'S DESCRIPTOR (2026-11-19 — the single child path): the
    // seed's identity rides the event as STRUCTURED data ✓ — the format
    // id ✓, the fact count ✓, the checkpoint flag ✓, the digest ✓ — so
    // the projection can lift it ✓ and the request-shape log can report
    // it ✓ WITHOUT matching the message's text ✓.
    {
      rapidjson::Value seedV(rapidjson::kObjectType);
      seedV.AddMember("format", makeString(seed.formatId, alloc), alloc);
      seedV.AddMember("facts", makeInt64(seed.entries), alloc);
      seedV.AddMember("checkpoint", makeBool(seed.hasCheckpoint), alloc);
      seedV.AddMember("digest", makeString(seed.digest, alloc), alloc);
      u.AddMember("seed", seedV, alloc);
    }
    ctx_->appendEvent(child, "user/message",
                      nexus::surfacePayload(serializeJson(u)));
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
  // THE HAND-OFF ✓ — the child is registered and alive ✓; the caller's
  // guard owns the row from here ✓.
  prepGuard.release();
  return child;
}

// === The STATUS registry (2026-12-08) =====================================
//
// The main agent's window into the children it launched. ONE registry for
// EVERY dispatch path (the registration hook is prepChildSession ✓ — the
// single place a child session id is minted ✓). The engine's own
// background_ registry stays UNCHANGED ✓ — it is the live-children
// registry the pump drives ✓; this is the STATUS view ✓.

void SubagentRunner::registerStatus(const std::string& childSession,
                                    const std::string& description,
                                    const std::string& origin, bool background) {
  StatusEntry e;
  e.childSession = childSession;
  // THE STORED DESCRIPTION IS CAPPED ✓ — it comes from the model's tool
  // arguments ✓, so its length is the model's whim ✓; the cap keeps one
  // row bounded (the answer's bound is the render cap in the plugin ✓).
  constexpr std::size_t kMaxStoredDescription = 200;
  e.description = description.size() > kMaxStoredDescription
                      ? description.substr(0, kMaxStoredDescription)
                      : description;
  e.origin = origin;
  e.background = background;
  e.state = "queued";
  // THE MONOTONIC CLOCK ✓ — the elapsed time is a DURATION ✓, so it
  // must not follow a wall-clock adjustment ✓ (steady_clock ✓).
  e.registeredAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
  status_.push_back(std::move(e));
}

void SubagentRunner::markStatusRunning(const std::string& childSession) {
  for (auto& e : status_)
    if (e.childSession == childSession && e.state == "queued")
      e.state = "running";
}

// === The per-child STATUS GUARD (2026-12-10) ============================
//
// A child's drive can UNWIND before it reaches its explicit terminal
// transition — an exception from the engine, a sink callback, an
// allocation failure. The client dies with the stack; the status row
// would stay "queued"/"running" FOREVER, and the model would see a child
// as alive after its engine is gone. The guard marks the row "failed"
// during unwinding unless a terminal state was committed.

SubagentRunner::StatusGuard::StatusGuard(SubagentRunner& runner,
                                          std::string childSession)
    : runner_(&runner), childSession_(std::move(childSession)) {}

SubagentRunner::StatusGuard::~StatusGuard() {
  if (committed_ || !runner_) return;
  // A DESTRUCTOR MUST NOT THROW ✓ — a failing allocation here would
  // terminate the process instead of unwinding cleanly ✓.
  try {
    runner_->finishStatus(childSession_, "failed");
  } catch (...) {
  }
}

void SubagentRunner::StatusGuard::commit(const std::string& state) {
  if (committed_) return;
  committed_ = true;
  if (runner_) runner_->finishStatus(childSession_, state);
}

void SubagentRunner::StatusGuard::release() { committed_ = true; }

void SubagentRunner::finishStatus(const std::string& childSession,
                                  const std::string& state) {
  for (auto& e : status_)
    if (e.childSession == childSession) e.state = state;
  // THE SETTLED RING'S BOUND ✓ — the terminal rows are pruned to the
  // newest kStatusSettledRingCap ✓ (the oldest go first ✓). The live rows
  // are NEVER pruned ✓ (they mirror the live children ✓).
  pruneSettledStatus(status_, kStatusSettledRingCap);
}

void SubagentRunner::accumulateStatus(const ChildEvent& ev) {
  // ONLY the child's ANSWER counts ✓ — the reasoning deltas are the
  // child's THINKING ✓, not its output ✓ (the model wants the answer ✓).
  if (ev.kind != ChildEvent::Kind::Text &&
      ev.kind != ChildEvent::Kind::Usage)
    return;
  for (auto& e : status_) {
    if (e.childSession != ev.childSession) continue;
    if (ev.kind == ChildEvent::Kind::Text)
      appendProgressTail(e.progress, ev.text, kStatusProgressCap);
    else {
      e.tokensIn = ev.usage.inputTokens;
      e.tokensOut = ev.usage.outputTokens;
    }
    return;
  }
}

std::function<void(const SubagentRunner::ChildEvent&)>
SubagentRunner::statusTap() {
  return [this](const ChildEvent& ev) { accumulateStatus(ev); };
}

std::vector<SubagentRunner::ChildStatus> SubagentRunner::statusSnapshot(
    bool withProgress) const {  const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
  std::vector<ChildStatus> out;
  out.reserve(status_.size());
  for (const auto& e : status_) {
    ChildStatus s;
    s.childSession = e.childSession;
    s.description = e.description;
    s.origin = e.origin;
    s.state = e.state;
    s.background = e.background;
    s.elapsedMs = e.registeredAtMs > 0 ? nowMs - e.registeredAtMs : 0;
    s.tokensIn = e.tokensIn;
    s.tokensOut = e.tokensOut;
    // THE PROGRESS COPY IS OPTIONAL ✓ — the summary form never needs
    // the tails (copying them for every child made the answer's cost
    // O(children x 4 KiB) for nothing ✓).
    if (withProgress) s.progress = e.progress;
    out.push_back(std::move(s));
  }
  return out;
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
  // REA recovery (Task 4): the executable paging line ✓ — a compact JSON
  // line right after the marker ✓ (the marker stays byte-identical ✓ — the
  // existing extraction finds its path at the ']' ✓); the SAME builder as
  // the shell/job_output sites ✓. Fail-open: the spill-write-failure path
  // above returns early with NO line ✓ (no path → nothing to page ✓).
  const std::string deliveryLine = lossyDeliveryLine(path);
  return full.substr(0, half) + "\n[subagent reply truncated; full reply: " +
         path + "]\n" +
         (deliveryLine.empty() ? std::string() : deliveryLine + "\n") +
         full.substr(full.size() - half);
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
    const std::function<void(const LlamaClient::ToolEvent&)>& forwarder,
    const std::function<void(const SubagentRunner::ChildEvent&)>& statusTap) {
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
    // The STATUS tap still rides the child's stream ✓ — the status view
    // must not depend on the lane's presence ✓ (a headless runner still
    // reports the child's progress ✓).
    if (statusTap)
      SubagentRunner::wireChildEventLaneTo(client, childSession, description,
                                            background, statusTap);
    return;
  }
  // THE LANE ✓ — the child's own view ✓ — the runner's status tap rides
  // along ✓ (the progress tail ✓).
  const auto laneSink = chainStatusTap(childSink, statusTap);
  client.setToolEventSink(
      [laneSink, childSession, description,
       background](const LlamaClient::ToolEvent& ev) {
        SubagentRunner::ChildEvent ce;
        ce.kind = ev.start ? SubagentRunner::ChildEvent::Kind::ToolStart
                           : SubagentRunner::ChildEvent::Kind::ToolEnd;
        ce.childSession = childSession;
        ce.description = description;
        ce.background = background;
        ce.tool = ev;  // the RAW event — the child's own buffer paints it
                       // as its native tool row ✓
        laneSink(ce);
      });
  SubagentRunner::wireChildEventLaneTo(client, childSession, description,
                                        background, laneSink);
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

  // ONE ENGINE (2026-11-19 — the single child path): the sequential child
  // is a WAVE OF ONE ✓ — the async engine ✓ (the typed log's fold ✓ — the
  // SEED rides ✓) — the same construction path ✓ (beginChild ✓) — the same
  // result shape ✓. The legacy sync engine (the deprecated
  // conversation_history ✓) leaves the child path ✓ — the seed was
  // invisible to it ✓ (the live defect ✓).
  ChildRequest req;
  req.description = description;
  req.prompt = prompt;
  req.model = modelOverride;
  req.origin = "run";
  std::atomic<bool> never{false};
  const auto results = runParallel({req}, never);
  if (results.empty()) {
    error = "child produced no output";
    return {};
  }
  const ChildResult& r = results.front();
  if (!r.ok) {
    // THE FAILURE TEXT: the plugin composes "Error: " + err ✓ — so `err`
    // must NOT carry the prefix itself ✓. The wave's body MAY already
    // carry it ✓ (the refusals ✓) — strip exactly one ✓ so the model sees
    // exactly one ✓ (the UI's error paint keys on it ✓).
    error = r.body;
    const std::string prefix = "Error: ";
    if (error.rfind(prefix, 0) == 0) error = error.substr(prefix.size());
    return {};
  }
  return r.body;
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
    const std::function<void(const SubagentRunner::ChildEvent&)>& statusTap,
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
            const std::string& toolName, const rapidjson::Value& args) {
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
  // THE CHILD GETS THE SEED ONLY ✓ (2026-11-19 — the single child path):
  // no memory block ✓ — the seed IS the handoff ✓ (the same learned records
  // would otherwise ride twice ✓).
  client->setMemoryInjection(false);
  if (systemPromptProvider) client->setSystemPrompt(systemPromptProvider());
  if (forwarder || childSink || statusTap) {
    // ONE WIRING ✓ (2026-11-14): the child's tool events go to the lane ✓
    // (the parent's inline rows showed the same work twice ✓). The
    // runner's OWN status tap rides along ✓ — independently of the lane ✓
    // (the status view must not depend on a UI consumer ✓).
    wireChildToolEvents(*client, childSession, req.description,
                        req.background, childSink, forwarder, statusTap);
  }
  // THE PER-CHILD USAGE CHANNEL ✓ (2026-11-20): the child's own counters
  // ride the lane's event stream ✓ (TYPED ✓ — never parsed out of prose ✓)
  // so the focused lane's gauge shows the CHILD's occupancy ✓.
  //
  // The sink fires on the child's worker thread ✓ — the same thread as the
  // child's tool events ✓ — and the UI marshals it onto the UI thread ✓.
  const auto usageSink = chainStatusTap(childSink, statusTap);
  if (usageSink) {
    client->setUsageSink(
        [usageSink, childSession, description = req.description,
         background = req.background](const LlamaClient::UsageTotals& usage) {
          SubagentRunner::ChildEvent ce;
          ce.kind = SubagentRunner::ChildEvent::Kind::Usage;
          ce.childSession = childSession;
          ce.description = description;
          ce.background = background;
          ce.usage = usage;
          usageSink(ce);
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
      /// THE PER-CHILD STATUS GUARD (2026-12-10) ✓ — it lives with the
      /// wave entry ✓, so an exception anywhere in this child's drive
      /// (the engine, a sink callback) marks the row "failed" as the
      /// wave unwinds ✓ — never a permanently "running" row ✓.
      std::unique_ptr<StatusGuard> guard;
    };
    std::vector<LiveChild> wave;
    for (std::size_t i = next; i < waveEnd; ++i) {
      std::string err;
      long long seeded = 0;
      // C1+C2: the SAME session prep as run() — durable seq name +
      // boundary history copy (parallel children inherit the parent's
      // completed turns like sequential ones always did).
      const std::string childSession =
          prepChildSession(childDepth, seeded,
                           children[i].origin.empty() ? "parallel"
                                                      : children[i].origin,
                           children[i].prompt, children[i].description, err);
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
                               statusTap(), permissionForwarder_, gatedTools_,
                               childSession, &err);
      LiveChild lc;
      lc.req = children[i];
      lc.childSession = childSession;
      lc.guard = std::make_unique<StatusGuard>(*this, childSession);
      lc.client = std::move(client);
      if (!lc.client) {
        lc.guard->commit("failed");
        ChildResult r;
        r.callId = lc.req.callId;
        r.body = "Error: " + err;
        out.push_back(std::move(r));
      } else {
        markStatusRunning(lc.childSession);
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
          if (lc.guard) lc.guard->commit("cancelled");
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
          const nexus::LlamaClient::TurnResult result =
              lc.client->takeTurnResult();
          const auto usage = lc.client->usageTotals();
          ChildResult r;
          r.callId = lc.req.callId;
          // THE TYPED TURN RESULT (2026-12-04): the engine hands the
          // reply's prose + an explicit ok flag — no envelope decode, no
          // error-prefix heuristic.
          const auto outcome = childOutcome(result);
          r.ok = outcome.ok;
          const std::string& decoded = outcome.text;
          std::string spill;
          std::string payload = r.ok
                                    ? boundedReplyWithSpill(decoded, &spill)
                                    : std::string();
          if (r.ok && decodedReplyIsEmpty(decoded))
            payload = "(subagent returned no output)";
          r.body = r.ok
              ? "Subagent '" + lc.req.description + "' (" +
                    lc.childSession + ") completed. " +
                    lc.req.description + " · " +
                    std::to_string(usage.inputTokens) + " tok in / " +
                    std::to_string(usage.outputTokens) + " tok out" +
                    std::string("\n\n") + payload
              : outcome.error;
          // THE CHILD'S OWN SESSION (the 2026-11-22 bundle, Task 4): the
          // body names WHICH child finished ✓ (the model's tool result
          // must identify the child, not just its description ✓).
          r.childSession = lc.childSession;
          r.tokensIn = usage.inputTokens;
          r.tokensOut = usage.outputTokens;
          out.push_back(std::move(r));
          lc.done = true;
          if (lc.guard) lc.guard->commit(outcome.ok ? "settled" : "failed");
          if (childEventSink_) {
            ChildEvent settled;
            settled.kind = ChildEvent::Kind::Settled;
            settled.childSession = lc.childSession;
            // THE LANE'S LABEL (the parity with run() ✓ and runBackground ✓):
            // the child's DESCRIPTION ✓ — never the session id ✓.
            settled.description = lc.req.description;
            settled.background = lc.req.background;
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

std::vector<SubagentRunner::ChildResult> SubagentRunner::runBackground(
    std::vector<ChildRequest> children, std::string& error) {
  std::vector<ChildResult> out;
  if (children.empty()) {
    error = "background: no children requested";
    return out;
  }
  const int childDepth = parentDepth() + 1;
  if (childDepth > maxDepth_) {
    error = "subagent delegation depth exceeded (max " +
            std::to_string(maxDepth_) + ")";
    return out;
  }
  if (!ctx_ || session_.empty()) {
    error = "no active session";
    return out;
  }
  backgroundCancelReason_.clear();
  std::string ids;
  // The children registered by THIS call — a whole-group refusal rolls
  // them back (a refusal must not leave orphan children running with no
  // result body).
  const std::size_t firstNew = background_.size();
  for (auto& c : children) {
    std::string err;
    long long seeded = 0;
    const std::string childSession =
        prepChildSession(childDepth, seeded, "bg", c.prompt, c.description, err);
    if (childSession.empty()) {
      error = err;
      background_.resize(firstNew);
      out.clear();
      return out;
    }
    BackgroundChild bc;
    bc.req = c;
    bc.childSession = childSession;
    // THE REGISTRATION GUARD (2026-12-10) ✓ — the child is queued until
    // the pump promotes it ✓; an exception before the hand-off must not
    // leave the row "queued" forever ✓.
    StatusGuard guard(*this, childSession);
    background_.push_back(std::move(bc));
    // THE CHILD IS IN THE REGISTRY ✓ — the pump owns its lifecycle now ✓.
    guard.release();
    if (!ids.empty()) ids += ", ";
    ids += c.description + " (" + childSession + ")";
    // THE PER-CHILD BODY (the 2026-11-22 bundle, Task 4): each call owns
    // its OWN body — its own description + its own session + the
    // notification promise ✓ (the old shape gave every same-round call
    // the SAME combined launch notice).
    const BackgroundLaunch launch = backgroundLaunch(c.description, childSession);
    ChildResult r;
    r.callId = c.callId;
    r.childSession = launch.session;
    r.body = launch.body;
    r.ok = true;
    r.order = out.size();
    out.push_back(std::move(r));
  }
  Logger::log("[subagent] background: " + std::to_string(children.size()) +
                  " child(ren) registered: " + ids,
              Logger::INFO, "subagent");
  return out;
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
      // THE PROMOTION GUARD (2026-12-10) ✓ — an exception in beginChild
      // must not leave the row "queued" forever ✓.
      StatusGuard guard(*this, bc.childSession);
      auto client = beginChild(bc.req, parentConfig_, ctx_, skills_,
                               pluginLibDir_, systemPromptProvider_,
                               toolEventForwarder_, childEventSink_,
                               statusTap(), permissionForwarder_, gatedTools_,
                               bc.childSession, &err);
      if (client) {
        bc.client = std::move(client);
        ++live;
        markStatusRunning(bc.childSession);
        // THE CHILD IS LIVE ✓ — its row moves on with the pump ✓.
        guard.release();
      } else {
        Logger::log("[subagent] background promote failed: " + err,
                    Logger::WARN, "subagent");
        bc.done = true;
        guard.commit("failed");
        if (settleSink_)
          settleSink_("[subagent failed: " + bc.req.description + "]\n" + err);
      }
    }
  }

  for (auto& bc : background_) {
    if (bc.done) continue;
    // THE PER-CHILD DRIVE GUARD (2026-12-10) ✓ — the row must never
    // stay non-terminal after the child's engine is gone ✓. It is
    // released (not committed) on the paths where the child legitimately
    // continues ✓ (queued ✓, still running ✓).
    StatusGuard guard(*this, bc.childSession);
    if (bc.cancelRequested) {
      // The operator interrupted THIS child (the picker's ctrl+d): tear
      // the client down and settle it as cancelled (the notice rides the
      // settle sink — the parent learns the child stopped).
      bc.client.reset();
      bc.done = true;
      guard.commit("cancelled");
      if (settleSink_)
        settleSink_("[subagent cancelled: " + bc.req.description + "] " +
                    bc.cancelReason);
      continue;
    }
    if (cancelled) {
      bc.client.reset();  // teardown aborts the in-flight turn; queued
                          // children never start
      bc.done = true;
      guard.commit("cancelled");
      if (settleSink_)
        settleSink_("[subagent cancelled: " + bc.req.description + "] " +
                    backgroundCancelReason_);
      continue;
    }
    // QUEUED ✓ — waiting for a free lane ✓; the row stays "queued" ✓.
    if (!bc.client) {
      guard.release();
      continue;
    }
    if (!bc.client->pumpActiveTurn()) {
      const nexus::LlamaClient::TurnResult result =
          bc.client->takeTurnResult();
      bc.done = true;
      // The typed result: ok is the engine's own flag, the text is the
      // reply's prose (never a JSON envelope).
      const auto outcome = childOutcome(result);
      const bool ok = outcome.ok;
      guard.commit(ok ? "settled" : "failed");
      const std::string& decoded = outcome.text;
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
                              outcome.error
                        : "[subagent settled: " + bc.req.description + "]\n" +
                              payload);
      }
      bc.client.reset();
    } else {
      // STILL RUNNING ✓ — the row stays "running" ✓ (the next pump
      // iteration takes over ✓); the guard stands down ✓.
      guard.release();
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

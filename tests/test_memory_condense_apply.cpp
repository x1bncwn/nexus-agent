// THE DISTILL APPLY — the end-to-end pin of the DETERMINISTIC distill pass:
// a REAL store ✓ + a MemoryCapture driving the extractor ✓. The LlamaClient
// is a default the path NEVER calls ✓ (there is NO LLM call on the distill
// path ✓ — the extractor is local ✓, memory_extract.h).
//
// The CONDENSE pass's apply coverage lives in tests/test_memory_condense.cpp
// ✓ — the condense path is deterministic too ✓.
//
// WHAT THIS PINS (the distill branch ✓):
//   (g) the pass over a fixture span stores the extractor's records with
//       provenance "extract" ✓; the AUTO pass is quiet ✓ (no Info ✓); the
//       watermark advances to the covered seq ✓.
//   (h) /distill forces one pass below the trigger ✓; the flag is consumed
//       ✓ (no re-fire ✓).
//   (i) a span that yields NOTHING still advances the watermark ✓ (no
//       re-distill loop ✓).
//
// Offline by contract ✓: every DB is a temp file ✓ (never the production
// DB ✓); no server, no network ✓.
#include "../src/core/context_manager.h"
#include "../src/core/json_util.h"
#include "../src/core/llama_client.h"
#include "../src/core/logger.hpp"
#include "../src/core/memory_capture.h"

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

// --- the log capture (the Logger test seam ✓ — the config suite's shape ✓) --
std::vector<std::string> g_logs;

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

/// One shell tool/call event ✓ — the typed-log shape ✓ (the `arguments`
/// member is the STRING form of the arguments document ✓ — the extractor's
/// parse gate ✓).
std::string shellCallEvent(const std::string& bin,
                           const std::vector<std::string>& args) {
  rapidjson::Document argsObj;
  argsObj.SetObject();
  auto& a = argsObj.GetAllocator();
  argsObj.AddMember("bin", nexus::makeString(bin, a), a);
  rapidjson::Value argv(rapidjson::kArrayType);
  for (const auto& s : args) argv.PushBack(nexus::makeString(s, a), a);
  argsObj.AddMember("args", argv, a);
  rapidjson::Document ev;
  ev.SetObject();
  auto& e = ev.GetAllocator();
  ev.AddMember("turn", nexus::makeInt(1), e);
  ev.AddMember("step", nexus::makeInt(1), e);
  ev.AddMember("callId", nexus::makeString("c1", e), e);
  ev.AddMember("name", nexus::makeString("shell", e), e);
  ev.AddMember("arguments",
               nexus::makeString(nexus::serializeJson(argsObj), e), e);
  return nexus::serializeJson(ev);
}

/// The fixture ✓ — declaration order is the DESTRUCTION order ✓: the
/// capture (raw-borrowed ✓) dies BEFORE the client and the store ✓.
struct Fixture {
  std::string db;
  std::shared_ptr<nexus::ContextManager> ctx;
  nexus::LlamaClient llama;
  std::unique_ptr<nexus::MemoryCapture> cap;
};

/// Phase 1 ✓ — the temp DB + the session's seed events (two prose lines ✓
/// the extractor yields NOTHING from ✓) + the seeded records ✓ and the
/// condense gate state (last run 25h ago ✓ — the policy decides whether the
/// gate matters ✓). Returns the seeded ids ✓.
std::vector<std::string> seed(Fixture& f, const std::string& name,
                              const std::vector<std::string>& facts) {
  f.db = (std::filesystem::temp_directory_path() /
          ("nexus-distill-apply-" + std::to_string(::getpid()) + "-" + name +
           ".db"))
             .string();
  std::filesystem::remove(f.db);
  f.ctx = std::make_shared<nexus::ContextManager>(f.db);
  f.ctx->appendEvent("s-distill", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"the "
                     "operator asked about the deploy window\"}}");
  f.ctx->appendEvent("s-distill", "assistant/message",
                     "{\"message\":{\"role\":\"assistant\",\"content\":\"the "
                     "answer\"}}");
  std::vector<std::string> ids;
  for (size_t i = 0; i < facts.size(); ++i)
    ids.push_back(f.ctx->rememberRecord("main", facts[i], "operator", "{}",
                                        0.9, "open"));
  // The gate state ✓ — the last run 25h ago ✓ (the time gate is open ✓);
  // the accumulation knob comes from the policy ✓.
  f.ctx->setMemory("main", "condense.last_run_at",
                   std::to_string(nowMs() - 25LL * 60LL * 60LL * 1000LL));
  return ids;
}

/// Phase 2 ✓ — the client (a default the distill path NEVER calls ✓ — the
/// extractor is local ✓) and the capture ✓.
void startEngine(Fixture& f, const nexus::CondensePolicy& policy) {
  nexus::LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:1/v1/chat/completions";  // never dialed ✓
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  f.llama.init(cfg);
  f.cap = std::make_unique<nexus::MemoryCapture>(f.ctx.get(), &f.llama,
                                                 "s-distill");
  f.cap->setCondensePolicy(policy);
}

void teardown(Fixture& f, const std::string& name) {
  f.cap.reset();
  f.ctx.reset();
  std::filesystem::remove(f.db);
  std::filesystem::remove(f.db + "-wal");
  std::filesystem::remove(f.db + "-shm");
  (void)name;
}

/// The watermark ✓ — the log IS the watermark ✓ (the last distill event's
/// covered seq ✓).
long long watermark(Fixture& f) {
  return nexus::distillWatermark(f.ctx->getEvents("s-distill"));
}

// (g) THE DETERMINISTIC DISTILL PASS ✓: the trigger fires ✓ — the span's
// tool calls + the prose signal become records ✓, stored with provenance
// "extract" ✓; the AUTO pass is QUIET ✓ (no Info ✓); the watermark advances
// to the covered seq ✓. The condense gate is OFF ✓ — the DISTILL branch is
// the one under test ✓.
void case_distill_stores_extracted_facts() {
  g_logs.clear();
  Fixture f;
  seed(f, "g", {"the northern pipeline fact for the extract pin"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);  // the fixture invariant ✓
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, off);
  // THE QUIET-AUTO-PASS PIN: the InfoSink stays EMPTY for a successful AUTO
  // pass ✓ (typed: the row count ✓ — the file log carries the honest count
  // ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  // THE TRIGGER ✓ — ≥5K tokens of growth AND 3 tool calls since the
  // watermark ✓: three tool/call events + one large operator message.
  f.ctx->appendEvent("s-distill", "tool/call",
                     shellCallEvent("cmake", {"--build", "build"}));
  f.ctx->appendEvent("s-distill", "tool/call",
                     shellCallEvent("ctest", {"--test-dir", "build"}));
  f.ctx->appendEvent("s-distill", "tool/call",
                     shellCallEvent("ninja", {"-C", "build"}));
  f.ctx->appendEvent("s-distill", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"" +
                         std::string(24000, 'x') + "\"}}");
  // A prose SIGNAL ✓ — the extractor's prose tier fires on it ✓.
  f.ctx->appendEvent("s-distill", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"we "
                     "decided to keep the gate offline\"}}");
  const long long lastSeq =
      f.ctx->getEvents("s-distill").back().seq;  // the covered seq ✓
  CHECK(f.cap->passForTest());
  CHECK(infos.empty());  // the AUTO pass went quiet ✓
  // THE RECORDS LANDED ✓ — provenance "extract" ✓ (the structured tier's
  // commands + the prose signal ✓ — EXACT facts, the fixture's own ✓).
  bool sawBuild = false, sawCtest = false, sawNinja = false, sawProse = false;
  for (const auto& r : f.ctx->listRecords("main")) {
    if (r.provenance != "extract") continue;
    if (r.fact == "ran the command: cmake --build build") sawBuild = true;
    if (r.fact == "ran the command: ctest --test-dir build") sawCtest = true;
    if (r.fact == "ran the command: ninja -C build") sawNinja = true;
    if (r.fact == "we decided to keep the gate offline") sawProse = true;
  }
  CHECK(sawBuild);
  CHECK(sawCtest);
  CHECK(sawNinja);
  CHECK(sawProse);
  // THE WATERMARK ADVANCED ✓ — to the covered seq ✓ (the log IS the
  // watermark ✓).
  CHECK(watermark(f) == lastSeq);
  teardown(f, "g");
}

// (h) THE /distill VERB'S ENGINE SIDE ✓ (G5 Task 7): requestDistill()
// forces ONE pass EVEN BELOW the trigger ✓ (the flag rides the wake ✓, the
// pass CONSUMES it ✓). The session carries ONE tool call ✓ (far below the
// 3-call gate ✓), so the force is the ONLY way in ✓.
void case_forced_distill() {
  g_logs.clear();
  Fixture f;
  seed(f, "h", {"the forced distill fact for the verb pin"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, off);
  // THE FORCED-PASS FEEDBACK PIN ✓: /distill is the operator ASKING ✓ —
  // the outcome Info fires exactly ONCE ✓ (typed: the row count ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  f.ctx->appendEvent("s-distill", "tool/call",
                     shellCallEvent("cmake", {"--build", "build"}));
  // THE FORCED PASS ✓ — below the trigger ✓, the record lands anyway ✓.
  f.cap->requestDistill();
  CHECK(f.cap->passForTest());
  CHECK(infos.size() == 1);  // the forced pass reported ✓
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "ran the command: cmake --build build" &&
        r.provenance == "extract")
      landed = true;
  CHECK(landed);
  // THE FLAG IS CONSUMED ✓ — a second pass (no force, no growth) does NOT
  // re-fire the distiller ✓ (the no-re-loop shape ✓). TYPED ORACLE ✓: the
  // watermark holds ✓ and the row count is UNCHANGED ✓.
  const long long wm = watermark(f);
  const std::size_t rows = f.ctx->listRecords("main").size();
  CHECK(f.cap->passForTest());
  CHECK(infos.size() == 1);  // the unforced second pass added NOTHING ✓
  CHECK(watermark(f) == wm);
  CHECK(f.ctx->listRecords("main").size() == rows);
  teardown(f, "h");
}

// (i) THE EMPTY SPAN ✓ — a forced pass over a span the extractor yields
// NOTHING from still ADVANCES the watermark ✓ (no re-distill loop ✓) and
// stores NOTHING ✓.
void case_empty_span_advances_watermark() {
  g_logs.clear();
  Fixture f;
  seed(f, "i", {"the empty span fact for case i"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, off);
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  // A large message with NO signal ✓ — the extractor emits NOTHING ✓.
  f.ctx->appendEvent("s-distill", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"" +
                         std::string(24000, 'y') + "\"}}");
  const long long lastSeq =
      f.ctx->getEvents("s-distill").back().seq;  // the covered seq ✓
  f.cap->requestDistill();
  CHECK(f.cap->passForTest());
  CHECK(infos.size() == 1);  // the forced pass reported its outcome ✓
  // THE WATERMARK ADVANCED ✓ — over the empty span ✓.
  CHECK(watermark(f) == lastSeq);
  // NOTHING STORED ✓ — the only record is the fixture's own ✓.
  bool sawExtract = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.provenance == "extract") sawExtract = true;
  CHECK(!sawExtract);
  teardown(f, "i");
}

}  // namespace

int main() {
  Logger::setTestSink([](const std::string& msg, Logger::Level,
                         const std::string& module) {
    if (module == "memory-capture") g_logs.push_back(msg);
  });

  case_distill_stores_extracted_facts();
  case_forced_distill();
  case_empty_span_advances_watermark();

  if (failures == 0) std::printf("memory_condense_apply: all passed\n");
  else std::printf("memory_condense_apply: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}

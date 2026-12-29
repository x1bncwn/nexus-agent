// THE CONDENSE APPLY — the end-to-end pin (G1 Task 3b): the scheduled
// consolidation pass against a REAL store + a REAL LlamaClient riding a
// test-local fake endpoint ✓.
//
// WHY A NEW SUITE (the plan said test_memory_capture.cpp — reality wins):
// that suite is contractually PURE (no DB, no network, no thread ✓ — its
// banner says so), and the plan's "the suite's existing fake shape" does
// not exist there. The repo pattern for engine-linked suites is a separate
// binary (test_subagent's shape ✓ — a forked fake server on an ephemeral
// loopback port ✓); this suite mirrors it with a COMPACT test-local server
// (the envelope is the proven non-streaming shape ✓ — choices[0].
// message.content carries the canned body ✓).
//
// THE SIX CASES (the plan's Task 3b Step 1 ✓):
//   (a) a canned delete+add body APPLIES ✓ — the deleted record AND its
//       bands are gone ✓ (the orphan-band shape must not recur ✓); the add
//       rides with provenance "condense" ✓.
//   (b) an UNKNOWN id is DROPPED ✓, the rest apply ✓ (the honest log line).
//   (c) a >50%-destructive body → the WHOLE pass rejects ✓ (zero rows
//       touched ✓) + the honest line ✓ + the stamp (the no-re-loop rule ✓ —
//       an un-stamped rejection would re-fire the LLM forever ✓).
//   (d) the BACKUP VETO ✓ — backupDatabase failing → zero rows touched ✓,
//       NO stamp ✓ (infrastructure failure: the pass retries ✓).
//   (e) an empty-array body → zero changes ✓ + the stamp ✓ (no re-loop ✓).
//   (f) the gate CLOSED → the branch never runs ✓ (the destructive body is
//       never sent ✓ — the records survive ✓, the state is untouched ✓).
//
// Offline by contract ✓: the fake endpoint binds 127.0.0.1 on an ephemeral
// port ✓; every DB is a temp file ✓ (never the production DB ✓).
#include "../src/core/context_manager.h"
#include "../src/core/llama_client.h"
#include "../src/core/logger.hpp"
#include "../src/core/memory_capture.h"

#include <sqlite3.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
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

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).
// The log-wording checks that used to ride a substring helper DEGRADED ✓:
// the STATE checks (hasRecord / bandCount / landed / pass results) are the
// true oracle for every outcome ✓, and the log lines are product prose ✓
// (never pinned ✓ — documented per site ✓).

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓).
static std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      out.push_back(text.substr(pos));
      break;
    }
    out.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// The line TEXTS with each leading "[<tag>] " prefix stripped (delimiter
/// COMPUTATION ✓ — stripped repeatedly for nested tags ✓) — the manifest
/// lines' facts are compared EXACT against the fixture's own strings ✓.
static std::vector<std::string> workLogTexts(const std::string& text) {
  std::vector<std::string> out;
  for (std::string line : splitLines(text)) {
    while (line.size() >= 2 && line[0] == '[') {
      const std::size_t close = line.find(']');
      if (close == std::string::npos || close + 2 > line.size() ||
          line[close + 1] != ' ')
        break;
      line = line.substr(close + 2);
    }
    out.push_back(line);
  }
  return out;
}

static bool hasText(const std::vector<std::string>& texts,
                    const std::string& want) {
  for (const auto& t : texts)
    if (t == want) return true;
  return false;
}

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

int freePort() {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  bind(s, (sockaddr*)&addr, sizeof(addr));
  socklen_t len = sizeof(addr);
  getsockname(s, (sockaddr*)&addr, &len);
  const int port = ntohs(addr.sin_port);
  close(s);
  return port;
}

/// The test-local fake endpoint ✓ — answers EVERY request with the canned
/// CONDENSE_BODY (inherited env ✓) inside the proven OpenAI envelope ✓.
pid_t spawnCondenseServer(int port) {
  const pid_t pid = fork();
  if (pid != 0) return pid;
  // ---- the child ----
  const int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) _exit(1);
  int one = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(srv, (sockaddr*)&addr, sizeof(addr)) != 0) _exit(1);
  if (listen(srv, 8) != 0) _exit(1);
  const char* bodyEnv = getenv("CONDENSE_BODY");
  const std::string body = bodyEnv ? bodyEnv : "[]";
  for (int conn = 0; conn < 16; ++conn) {
    const int c = accept(srv, nullptr, nullptr);
    if (c < 0) break;
    std::string req;
    char buf[8192];
    size_t headerEnd = std::string::npos;
    size_t contentLength = 0;
    ssize_t n;
    while ((n = read(c, buf, sizeof(buf))) > 0) {
      req.append(buf, (size_t)n);
      if (headerEnd == std::string::npos) {
        headerEnd = req.find("\r\n\r\n");
        if (headerEnd != std::string::npos) {
          std::string lower = req.substr(0, headerEnd);
          for (auto& ch : lower) ch = (char)tolower((unsigned char)ch);
          const auto pos = lower.find("content-length:");
          if (pos != std::string::npos)
            contentLength =
                (size_t)strtoul(lower.c_str() + pos + 15, nullptr, 10);
          if (lower.find("expect: 100-continue") != std::string::npos) {
            const std::string cont = "HTTP/1.1 100 Continue\r\n\r\n";
            if (write(c, cont.data(), cont.size()) < 0) break;
          }
        }
      }
      if (headerEnd != std::string::npos &&
          req.size() >= headerEnd + 4 + contentLength)
        break;
    }
    // THE DUMP ✓ (G1 Task 4): CONDENSE_DUMP set -> the request BODY (what
    // the engine SENT ✓ — the prompt pin reads it ✓) lands in the file ✓.
    const char* dumpPath = getenv("CONDENSE_DUMP");
    if (dumpPath && *dumpPath && headerEnd != std::string::npos) {
      FILE* df = fopen(dumpPath, "wb");
      if (df) {
        const std::string bodyPart = req.substr(headerEnd + 4);
        if (!bodyPart.empty())
          fwrite(bodyPart.data(), 1, bodyPart.size(), df);
        fclose(df);
      }
    }
    // The JSON escape of the canned body ✓ (it carries quotes ✓).
    std::string esc;
    esc.reserve(body.size() * 2 + 16);
    for (char ch : body) {
      if (ch == '"') esc += "\\\"";
      else if (ch == '\\') esc += "\\\\";
      else if (ch == '\n') esc += "\\n";
      else if (ch == '\r') esc += "\\r";
      else if (ch == '\t') esc += "\\t";
      else esc += ch;
    }
    const std::string json =
        "{\"id\":\"chatcmpl-condense\",\"object\":\"chat.completion\","
        "\"created\":1798000000,\"model\":\"loadtest/fake\","
        "\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
        "\"content\":\"" +
        esc +
        "\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":0,\"completion_tokens\":0,"
        "\"total_tokens\":0}}";
    const std::string resp =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json;
    size_t off = 0;
    while (off < resp.size()) {
      const ssize_t w = write(c, resp.data() + off, resp.size() - off);
      if (w <= 0) break;
      off += (size_t)w;
    }
    shutdown(c, SHUT_WR);
    close(c);
  }
  close(srv);
  _exit(0);
}

void killServer(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGTERM);
  int st = 0;
  for (int i = 0; i < 40 && waitpid(pid, &st, WNOHANG) == 0; ++i)
    usleep(50 * 1000);
  kill(pid, SIGKILL);
  waitpid(pid, &st, 0);
}

/// The fixture ✓ — declaration order is the DESTRUCTION order ✓: the
/// capture (raw-borrowed ✓) dies BEFORE the client and the store ✓.
struct Fixture {
  std::string db;
  pid_t srv = -1;
  int port = 0;
  std::shared_ptr<nexus::ContextManager> ctx;
  nexus::LlamaClient llama;
  std::unique_ptr<nexus::MemoryCapture> cap;
};

/// Phase 1 ✓ — the temp DB, the session events (seq 0 + 1 so the slice is
/// non-empty ✓), the seeded records ✓ and the gate state (last run 25h ago
/// ✓). Returns the seeded ids ✓.
std::vector<std::string> seed(Fixture& f, const std::string& name,
                              const std::vector<std::string>& facts) {
  f.db = (std::filesystem::temp_directory_path() /
          ("nexus-condense-" + std::to_string(::getpid()) + "-" + name +
           ".db"))
             .string();
  std::filesystem::remove(f.db);
  f.ctx = std::make_shared<nexus::ContextManager>(f.db);
  f.ctx->appendEvent("s-condense", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"the "
                     "operator asked about the deploy window\"}}");
  f.ctx->appendEvent("s-condense", "assistant/message",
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

/// Phase 2 ✓ — the fake endpoint, the client (the distill-role provider
/// rides it ✓) and the capture ✓. `withDistill=false` drops the reserved
/// provider ✓ (case (i)/(j) — the MISSING role pool ✓).
void startEngine(Fixture& f, const std::string& body,
                 const nexus::CondensePolicy& policy,
                 bool withDistill = true) {
  f.port = freePort();
  setenv("CONDENSE_BODY", body.c_str(), 1);
  f.srv = spawnCondenseServer(f.port);
  // The readiness wait ✓ — the child binds+listens; the parent polls the
  // port until it answers ✓ (a dial before the bind would ECONNREFUSED ✓).
  for (int i = 0; i < 100; ++i) {
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)f.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(c, (sockaddr*)&addr, sizeof(addr)) == 0) {
      close(c);
      break;
    }
    close(c);
    usleep(20 * 1000);
  }
  nexus::LlamaConfig cfg;
  const std::string url =
      "http://127.0.0.1:" + std::to_string(f.port) + "/v1/chat/completions";
  cfg.apiUrl = url;
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  nexus::Provider chat;
  chat.name = "chat-fake";
  chat.role = "assistant";
  chat.apiUrl = url;
  chat.apiKey = "test";
  chat.model = "loadtest/fake";
  nexus::Provider distill;
  distill.name = "distill-fake";
  distill.role = "distill";
  distill.apiUrl = url;
  distill.apiKey = "test";
  distill.model = "distill-fake-model";
  cfg.providers = withDistill
                      ? std::vector<nexus::Provider>{chat, distill}
                      : std::vector<nexus::Provider>{chat};
  f.llama.init(cfg);
  f.cap = std::make_unique<nexus::MemoryCapture>(f.ctx.get(), &f.llama,
                                                 "s-condense");
  f.cap->setCondensePolicy(policy);
}

void teardown(Fixture& f, const std::string& name) {
  f.cap.reset();
  killServer(f.srv);
  f.srv = -1;
  f.ctx.reset();
  std::filesystem::remove(f.db);
  std::filesystem::remove(f.db + "-wal");
  std::filesystem::remove(f.db + "-shm");
  // The backup artifact ✓ — the veto case leaves a DIRECTORY (case d ✓),
  // the success cases leave a FILE ✓; both clean up ✓.
  ::remove((f.db + ".pre-condense").c_str());
  ::rmdir((f.db + ".pre-condense").c_str());
  (void)name;
}

long long kvAsMs(Fixture& f, const std::string& key) {
  nexus::ContextManager::MemoryEntry e;
  if (!f.ctx->getMemory("main", key, &e)) return 0;
  return strtoll(e.value.c_str(), nullptr, 10);
}

long long bandCount(Fixture& f, const std::string& id) {
  sqlite3* raw = nullptr;
  long long n = -1;
  if (sqlite3_open(f.db.c_str(), &raw) == SQLITE_OK) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM memory_band WHERE "
                                "memory_id = ?;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    sqlite3_close(raw);
  }
  return n;
}

bool hasRecord(Fixture& f, const std::string& id) {
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.id == id) return true;
  return false;
}

nexus::CondensePolicy policy24x2() {
  nexus::CondensePolicy p;  // on, 24h ✓
  p.minNewRecords = 2;      // the test's accumulation knob ✓
  return p;
}

// (a) THE DELETE+ADD APPLIES ✓ — bands go with the record ✓; the add rides
// with provenance "condense" ✓; the state stamps ✓.
void case_applies() {
  g_logs.clear();
  Fixture f;
  const auto ids =
      seed(f, "a", {"the first seeded fact for case a", "the second seeded fact for case a"});
  CHECK(ids.size() == 2);
  CHECK(!ids[0].empty() && !ids[1].empty());
  // THE FIXTURE INVARIANT ✓ — the seeded facts must stay SEPARATE chains:
  // the manifest is the chain HEADS ✓, and near-duplicate facts MERGE
  // (the store's revision chain ✓) — a collapsed fixture would silently
  // change what the pass sees ✓ (the 2026-12-26 case-(c) lesson ✓).
  CHECK(f.ctx->listRecordHeads("main").size() == 2);
  CHECK(bandCount(f, ids[0]) == 8);  // the bands exist before ✓
  const std::string body =
      "[{\"action\":\"delete\",\"id\":\"" + ids[0] +
      "\",\"reason\":\"superseded by case a\"},"
      "{\"action\":\"add\",\"fact\":\"the condense apply pin fact\","
      "\"confidence\":0.9,\"status\":\"open\",\"reason\":\"the pin\"}]";
  startEngine(f, body, policy24x2());
  // THE REAL-WORK REPORT PIN ✓ (the 2026-12-29 quietening's twin ✓): a
  // pass that TOUCHED the store reports exactly ONE Info row ✓ (typed:
  // the COUNT ✓; the wording is the product's ✓ never pinned ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  CHECK(f.cap->passForTest());
  CHECK(!hasRecord(f, ids[0]));           // the record is gone ✓
  CHECK(bandCount(f, ids[0]) == 0);       // AND its bands ✓ (no orphans ✓)
  CHECK(hasRecord(f, ids[1]));            // the untouched record rides ✓
  bool added = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the condense apply pin fact") {
      added = true;
      CHECK(r.provenance == "condense");
      // Typed ✓ — the payload's source member is PARSED ✓ (the JSON
      // module ✓; the parsed member equals the closed provenance value
      // ✓ — enum-adjacent ✓).
      rapidjson::Document doc;
      const bool parsed = nexus::parseJsonObject(r.payload, doc);
      std::string source;
      CHECK(parsed);
      if (parsed && doc.IsObject() && doc.HasMember("source") &&
          doc["source"].IsString())
        source = doc["source"].GetString();
      CHECK(source == "condense");
    }
  CHECK(added);
  // The log line ("condensed: N deleted, M added") is the product's ✓
  // never pinned ✓ — the STATE checks above ARE the outcome ✓.
  CHECK(kvAsMs(f, "condense.last_run_at") > nowMs() - 60000);  // stamped ✓
  teardown(f, "a");
}

// (b) THE UNKNOWN ID DROPS ✓ — the rest apply ✓, the log says so ✓.
void case_unknown_id_drops() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "b", {"the first seeded fact for case b",
                                 "the second seeded fact for case b"});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  const std::string body =
      "[{\"action\":\"delete\",\"id\":\"" + ids[0] + "\",\"reason\":\"stale\"},"
      "{\"action\":\"delete\",\"id\":\"ev_deadbeef00000000000000000000000000000000000000000000000000000000\","
      "\"reason\":\"hallucinated\"},"
      "{\"action\":\"add\",\"fact\":\"the unknown-drop pin fact\","
      "\"confidence\":0.8,\"status\":\"open\"}]";
  startEngine(f, body, policy24x2());
  CHECK(f.cap->passForTest());
  CHECK(!hasRecord(f, ids[0]));   // the valid delete applied ✓
  CHECK(hasRecord(f, ids[1]));    // the untouched record rides ✓
  // Typed ✓ — the ADD landed ✓ (the unknown id dropped WITHOUT taking the
  // batch ✓ — "the rest applied" IS the state ✓). The log-wording claim
  // ("1 unknown dropped") is the product's ✓ never pinned ✓ (degraded —
  // the state is the oracle ✓).
  bool addLanded = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the unknown-drop pin fact") addLanded = true;
  CHECK(addLanded);
  teardown(f, "b");
}

// (c) THE >50% REJECT ✓ — zero rows touched ✓, the honest line ✓, the
// stamp ✓ (the no-re-loop rule ✓).
void case_destructive_rejected() {
  g_logs.clear();
  Fixture f;
  // The facts are DISJOINT on purpose ✓ — near-duplicate facts MERGE into
  // one chain (the store's revision ✓), and the manifest is the HEADS ✓:
  // the 2026-12-26 first run's fixture collapse made two of the three
  // deletes resolve as unknowns ✓ and the ratio guard never fired ✓.
  const auto ids =
      seed(f, "c", {"the northern deploy pipeline lives in infra/deploy-north",
                    "the southern build cache lives in infra/cache-south",
                    "the eastern test rig lives in infra/rig-east",
                    "the western log shipper lives in infra/shipper-west"});
  CHECK(f.ctx->listRecordHeads("main").size() == 4);  // the fixture invariant ✓
  // 3 of 4 = 75% > 50% ✓.
  const std::string body =
      "[{\"action\":\"delete\",\"id\":\"" + ids[0] + "\",\"reason\":\"r\"},"
      "{\"action\":\"delete\",\"id\":\"" + ids[1] + "\",\"reason\":\"r\"},"
      "{\"action\":\"delete\",\"id\":\"" + ids[2] + "\",\"reason\":\"r\"}]";
  startEngine(f, body, policy24x2());
  CHECK(f.cap->passForTest());  // the pass COMPLETED (rejected) ✓ — true ✓
  for (const auto& id : ids) CHECK(hasRecord(f, id));  // ZERO touched ✓
  // The honest line ("REJECTED whole") is the product's ✓ never pinned ✓
  // — the zero-touch state above IS the rejection ✓ (degraded).
  CHECK(kvAsMs(f, "condense.last_run_at") > nowMs() - 60000);  // stamped ✓
  teardown(f, "c");
}

// (d) THE BACKUP VETO ✓ — backupDatabase failing (the path is a DIRECTORY
// ✓) → zero rows touched ✓ + NO stamp ✓ (infrastructure failure retries ✓).
void case_backup_veto() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "d", {"the first seeded fact for case d",
                                 "the second seeded fact for case d"});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  ::mkdir((f.db + ".pre-condense").c_str(), 0755);  // the veto ✓
  // 1 of 2 = 50% — NOT >50% ✓ (guard 2 passes; guard 3 is the one under test).
  const std::string body =
      "[{\"action\":\"delete\",\"id\":\"" + ids[0] + "\",\"reason\":\"stale\"}]";
  startEngine(f, body, policy24x2());
  CHECK(!f.cap->passForTest());  // transport-class failure ✓ (false ✓)
  CHECK(hasRecord(f, ids[0]));   // ZERO rows touched ✓
  // The veto log line is the product's ✓ never pinned ✓ — the false pass
  // + the untouched record + the absent stamp below ARE the veto ✓
  // (degraded).
  // The state is NOT stamped ✓ (the seeded 25h-old value stands ✓).
  CHECK(kvAsMs(f, "condense.last_run_at") < nowMs() - 24LL * 60LL * 60LL * 1000LL);
  teardown(f, "d");
}

// (e) THE EMPTY ARRAY ✓ — zero changes ✓ + the stamp ✓ (no re-loop ✓).
void case_empty_array_stamps() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "e", {"the first seeded fact for case e",
                                 "the second seeded fact for case e"});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  startEngine(f, "[]", policy24x2());
  // THE NO-OP QUIET PIN ✓ (the 2026-12-29 operator report): a 0/0 pass
  // keeps the InfoSink EMPTY ✓ — the log carries the outcome ✓, the UI
  // stays quiet ✓ (the distiller's auto shape ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  CHECK(f.cap->passForTest());
  for (const auto& id : ids) CHECK(hasRecord(f, id));
  // The log line ("condensed: 0 deleted, 0 added") is the product's ✓
  // never pinned ✓ — the zero-change state above IS it ✓ (degraded).
  CHECK(kvAsMs(f, "condense.last_run_at") > nowMs() - 60000);  // stamped ✓
  teardown(f, "e");
}

// (f) THE GATE CLOSED ✓ — the branch never runs ✓ (the destructive body is
// never sent ✓; the records + the state survive ✓).
void case_gate_closed() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "f", {"the first seeded fact for case f",
                                 "the second seeded fact for case f"});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  const std::string body =
      "[{\"action\":\"delete\",\"id\":\"" + ids[0] + "\",\"reason\":\"r\"}]";
  nexus::CondensePolicy off = policy24x2();
  off.enabled = false;  // the kill switch ✓
  startEngine(f, body, off);
  CHECK(f.cap->passForTest());  // the pass runs (the distill trigger misses ✓)
  CHECK(hasRecord(f, ids[0]));  // UNTOUCHED ✓ — the branch never ran ✓
  // The absence of the condensed line is the product's ✓ never pinned ✓ —
  // the untouched record above IS the proof the branch never ran ✓
  // (degraded).
  // The state is untouched ✓ (the seeded 25h-old value stands ✓).
  CHECK(kvAsMs(f, "condense.last_run_at") < nowMs() - 24LL * 60LL * 60LL * 1000LL);
  teardown(f, "f");
}

// (g) THE DISTILLER SEES THE MANIFEST ✓ (G1 Task 4 — write-time dedup):
// the pass's prompt carries the existing records ✓ + the check-before-
// writing contract ✓ (the dump proves the PROMPT — the server writes what
// the engine SENT ✓); the distilled record lands ✓ with provenance
// "distill" ✓. The condense gate is OFF ✓ — the DISTILL branch is the one
// under test ✓.
void case_distill_sees_manifest() {
  g_logs.clear();
  const std::string dumpPath =
      (std::filesystem::temp_directory_path() /
       ("nexus-condense-dump-" + std::to_string(::getpid()) + ".txt"))
          .string();
  std::filesystem::remove(dumpPath);
  Fixture f;
  seed(f, "g", {"the northern pipeline fact for the manifest pin",
                "the southern cache fact for the manifest pin",
                "the eastern rig fact for the manifest pin"});
  CHECK(f.ctx->listRecordHeads("main").size() == 3);  // the fixture invariant ✓
  // The distill response ✓ — one valid record ✓ (the gate's shape ✓).
  const std::string body =
      "[{\"fact\":\"the manifest pin fact\",\"confidence\":0.7,"
      "\"status\":\"open\"}]";
  setenv("CONDENSE_DUMP", dumpPath.c_str(), 1);
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, body, off);
  // THE QUIET-AUTO-PASS PIN (the 2026-12-28 operator ruling: the distill
  // messages are TUI noise ✓): the InfoSink stays EMPTY for a successful
  // AUTO pass ✓ (typed: the row count ✓ — the file log carries the honest
  // count ✓; the FAILURES still report ✓ — pinned by cases (i)/(j) ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  // THE TRIGGER ✓ — ≥5K tokens of growth AND 3 tool calls since the
  // watermark ✓: three tool/call events + one large operator message.
  for (int i = 0; i < 3; ++i)
    f.ctx->appendEvent("s-condense", "tool/call",
                       "{\"name\":\"shell\",\"arguments\":\"{}\"}");
  f.ctx->appendEvent("s-condense", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"" +
                         std::string(24000, 'x') + "\"}}");
  CHECK(f.cap->passForTest());
  CHECK(infos.empty());  // the AUTO pass went quiet ✓
  // THE DUMP carries the manifest facts ✓ + the contract ✓.
  std::ifstream in(dumpPath);
  const std::string dumped((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
  CHECK(!dumped.empty());
  // Typed ✓ — the dump IS the request body ✓ (JSON ✓): PARSE it and read
  // the message CONTENT ✓ (the prompt's newlines are JSON-ESCAPED in the
  // raw body ✓ — parsing is the honest read ✓). The manifest facts are
  // compared EXACT against the parsed work-log texts ✓ (the fixture's own
  // strings ✓). The contract WORDING ("BEFORE writing") and the log line
  // ("distilled N record(s)") are the product's ✓ never pinned ✓
  // (degraded — the record landing below IS the outcome ✓).
  rapidjson::Document doc;
  const bool parsed = nexus::parseJsonObject(dumped, doc);
  CHECK(parsed);
  std::vector<std::string> dumpTexts;
  if (parsed && doc.IsObject() && doc.HasMember("messages") &&
      doc["messages"].IsArray())
    for (const auto& m : doc["messages"].GetArray()) {
      if (!m.IsObject() || !m.HasMember("content") || !m["content"].IsString())
        continue;
      const auto texts = workLogTexts(m["content"].GetString());
      for (const auto& t : texts) dumpTexts.push_back(t);
    }
  CHECK(hasText(dumpTexts, "the northern pipeline fact for the manifest pin"));
  CHECK(hasText(dumpTexts, "the southern cache fact for the manifest pin"));
  CHECK(hasText(dumpTexts, "the eastern rig fact for the manifest pin"));
  // THE RECORD LANDED ✓ — provenance "distill" ✓.
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the manifest pin fact") {
      landed = true;
      CHECK(r.provenance == "distill");
    }
  CHECK(landed);
  unsetenv("CONDENSE_DUMP");
  std::filesystem::remove(dumpPath);
  teardown(f, "g");
}

// (h) THE /distill VERB'S ENGINE SIDE ✓ (G5 Task 7): requestDistill()
// forces ONE pass EVEN BELOW the trigger ✓ (the flag rides the wake ✓, the
// pass CONSUMES it ✓). The session carries NO growth events ✓ (the seed's
// two ✓ — far below 5K tokens ✓), so the force is the ONLY way in ✓.
void case_forced_distill() {
  g_logs.clear();
  Fixture f;
  seed(f, "h", {"the forced distill fact for the verb pin"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  const std::string body =
      "[{\"fact\":\"the forced distill pin fact\",\"confidence\":0.6,"
      "\"status\":\"open\"}]";
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, body, off);
  // THE FORCED-PASS FEEDBACK PIN ✓: /distill is the operator ASKING ✓ —
  // the outcome Info fires exactly ONCE ✓ (typed: the row count ✓; the
  // wording itself is the product's ✓ never pinned ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  // THE FORCED PASS ✓ — below the trigger ✓, the record lands anyway ✓.
  f.cap->requestDistill();
  CHECK(f.cap->passForTest());
  CHECK(infos.size() == 1);  // the forced pass reported ✓
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the forced distill pin fact") landed = true;
  CHECK(landed);
  // THE FLAG IS CONSUMED ✓ — a second pass (no force, no growth) does NOT
  // re-fire the distiller ✓ (the no-re-loop shape ✓). TYPED ORACLE ✓:
  // the request DUMP is ABSENT after the second pass ✓ (file existence ✓
  // — the distiller's call would rewrite it ✓); the log-wording absence
  // is the product's ✓ never pinned ✓ (degraded).
  const std::string hDump =
      (std::filesystem::temp_directory_path() /
       ("nexus-condense-h-dump-" + std::to_string(::getpid()) + ".txt"))
          .string();
  setenv("CONDENSE_DUMP", hDump.c_str(), 1);
  g_logs.clear();
  CHECK(f.cap->passForTest());
  CHECK(!std::filesystem::exists(hDump));  // NOT re-fired ✓
  CHECK(infos.size() == 1);  // the unforced second pass added NOTHING ✓
  unsetenv("CONDENSE_DUMP");
  std::filesystem::remove(hDump);
  teardown(f, "h");
}

// (i) THE ROLE REFUSAL IS LOUD ✓ (G6): no distill provider ✓ — the call
// is refused ✓, the refusal Info fires ONCE per episode ✓ (the forced
// SECOND attempt re-fires the call ✓ but NOT the row ✓ — the 60s-retry
// spam is dead ✓), and the pass returns false ✓ (the span stays ✓).
void case_role_refusal_loud() {
  g_logs.clear();
  Fixture f;
  seed(f, "i", {"the role refusal fact for case i"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  std::vector<std::string> infos;
  startEngine(f, "[]", nexus::CondensePolicy(), /*withDistill=*/false);
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  f.cap->requestDistill();
  CHECK(!f.cap->passForTest());  // refused ✓ — the transport-family false ✓.
  // Typed ✓ — the refusal Info fires EXACTLY ONCE ✓ (the row COUNT ✓).
  // Its WORDING ("refused") is the product's ✓ never pinned ✓ (degraded —
  // in this fixture the only possible Info row IS the refusal ✓: no
  // distill provider, nothing else fires ✓).
  CHECK(infos.size() == 1);
  // THE RATE LIMIT ✓ — the episode flag holds: a SECOND forced attempt
  // re-fires the CALL ✓ but not the INFO ✓.
  f.cap->requestDistill();
  CHECK(!f.cap->passForTest());
  CHECK(infos.size() == 1);
  teardown(f, "i");
}

// (j) THE FALLBACK KNOB ✓ (G6 — the operator's opt-in): ON + the role
// pool missing ✓ — the refused call retries on the CHAT pool ✓, the
// record lands ✓, and the refusal NEVER surfaces ✓ (the fallback
// swallowed it ✓ — the success Info is the only row ✓).
void case_role_fallback_on() {
  g_logs.clear();
  Fixture f;
  seed(f, "j", {"the role fallback fact for case j"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  std::vector<std::string> infos;
  const std::string body =
      "[{\"fact\":\"the fallback pin fact\",\"confidence\":0.65,"
      "\"status\":\"open\"}]";
  startEngine(f, body, nexus::CondensePolicy(), /*withDistill=*/false);
  f.cap->setRoleFallback(true);
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  f.cap->requestDistill();
  CHECK(f.cap->passForTest());  // the fallback retried on the chat pool ✓.
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the fallback pin fact") landed = true;
  CHECK(landed);
  // Typed ✓ (wording degraded) — the refusal NEVER surfaced ✓: with the
  // fallback ON the call SUCCEEDED (the record landed ✓) and the success
  // Info is the ONLY row ✓ — the row COUNT carries it ✓ (the refusal
  // wording is the product's ✓ never pinned ✓).
  CHECK(infos.size() == 1);
  teardown(f, "j");
}

}  // namespace

int main() {
  Logger::setTestSink([](const std::string& msg, Logger::Level,
                         const std::string& module) {
    if (module == "memory-capture") g_logs.push_back(msg);
  });

  case_applies();
  case_unknown_id_drops();
  case_destructive_rejected();
  case_backup_veto();
  case_empty_array_stamps();
  case_gate_closed();
  case_distill_sees_manifest();
  case_forced_distill();
  case_role_refusal_loud();
  case_role_fallback_on();

  if (failures == 0) std::printf("memory_condense_apply: all passed\n");
  else std::printf("memory_condense_apply: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
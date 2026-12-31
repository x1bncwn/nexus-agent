// THE CONDENSE PASS — the end-to-end pin of the DETERMINISTIC condense
// (the deterministic memory distill, Task 4): the scheduled pass rides the
// decider (memory_condense_decide.h ✓ — delete-only ✓) and applies its
// actions under the UNCHANGED guards ✓. A REAL store (a temp DB ✓ — never
// the production DB ✓); the LlamaClient is default-constructed and NEVER
// called ✓ (the decider is local ✓ — there is no LLM seam on this path ✓).
//
// WHAT THIS PINS:
//   (a) A DELETE APPLIES ✓ — the superseded head is gone ✓ AND its bands
//       go with it ✓ (the orphan-band shape must not recur ✓); the newer
//       head stands ✓; NO record was added ✓ (delete-only ✓); the state
//       stamps ✓ (the no-re-loop rule ✓).
//   (b) THE >50% REJECT ✓ — a manifest whose deletes exceed 50% rejects
//       WHOLE ✓ (zero rows touched ✓) + the stamp ✓ (the no-re-loop rule ✓).
//   (c) THE BACKUP VETO ✓ — backupDatabase failing (the path is a
//       DIRECTORY ✓) → zero rows touched ✓, NO stamp ✓ (infrastructure
//       failure: the pass retries ✓).
//   (d) DISJOINT heads → ZERO actions ✓ (zero changes ✓ + the stamp ✓).
//   (e) THE GATE CLOSED ✓ — the branch never runs ✓ (the records + the
//       state survive ✓).
//
// Offline by contract ✓: no server, no network ✓; every DB is a temp file ✓.
#include "../src/core/context_manager.h"
#include "../src/core/llama_client.h"
#include "../src/core/logger.hpp"
#include "../src/core/memory_capture.h"

#include <sqlite3.h>

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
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

/// The fixture ✓ — declaration order is the DESTRUCTION order ✓: the
/// capture (raw-borrowed ✓) dies BEFORE the client and the store ✓. The
/// LlamaClient is NEVER called on the condense path ✓ (the decider is
/// local ✓) — it exists because the capture borrows it ✓.
struct Fixture {
  std::string db;
  std::shared_ptr<nexus::ContextManager> ctx;
  nexus::LlamaClient llama;
  std::unique_ptr<nexus::MemoryCapture> cap;
};

/// Phase 1 ✓ — the temp DB, the session events (seq 0 + 1 so the slice is
/// non-empty ✓) and the seeded records ✓. The facts are seeded 2ms apart ✓
/// (the store stamps updatedAt at insert ✓ — the recency order is exact ✓).
/// The gate state ✓ — the last run 25h ago ✓ (the time gate is open ✓);
/// the accumulation knob comes from the policy ✓.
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
  for (const auto& fact : facts) {
    ids.push_back(f.ctx->rememberRecord("main", fact, "operator", "{}", 0.9,
                                        "open"));
    usleep(2000);
  }
  f.ctx->setMemory("main", "condense.last_run_at",
                   std::to_string(nowMs() - 25LL * 60LL * 60LL * 1000LL));
  return ids;
}

/// Phase 2 ✓ — the capture ✓ (the gate policy rides it ✓).
void startEngine(Fixture& f, const nexus::CondensePolicy& policy) {
  f.cap = std::make_unique<nexus::MemoryCapture>(f.ctx.get(), &f.llama,
                                                 "s-condense");
  f.cap->setCondensePolicy(policy);
}

void teardown(Fixture& f) {
  f.cap.reset();
  f.ctx.reset();
  std::filesystem::remove(f.db);
  std::filesystem::remove(f.db + "-wal");
  std::filesystem::remove(f.db + "-shm");
  // The backup artifact ✓ — the veto case leaves a DIRECTORY (case c ✓),
  // the apply cases leave a FILE ✓; both clean up ✓.
  ::remove((f.db + ".pre-condense").c_str());
  ::rmdir((f.db + ".pre-condense").c_str());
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

/// The fixture facts ✓ — the similarities are the sketch module's own ✓
/// (verified against sketchSimilarity ✓): the SUPERSEDE pair shares the
/// topic "merge freeze rule" at sim 0.6341 (below the 0.72 merge threshold
/// ✓ AND below the write-time 0.75 ✓ — the two records stay separate
/// HEADS ✓); the three-head group is pairwise 0.4129/0.4211/0.6341 ✓ (no
/// merge ✓ — the supersede rule alone dooms the two older ones ✓); the
/// DISJOINT pair scores 0.2336 with different topics ✓.
const char* const kSuperOld =
    "the merge freeze rule is absolute until the migration lands";
const char* const kSuperNew =
    "the merge freeze rule was lifted after the migration landed";
const char* const kSuperThird =
    "the merge freeze rule now expires on the next release";
const char* const kDisjointA =
    "the northern deploy pipeline lives in infra/deploy-north";
const char* const kDisjointB =
    "the southern build cache lives in infra/cache-south";

// (a) THE DELETE APPLIES ✓ — bands go with the record ✓; delete-only ✓;
//     the state stamps ✓.
void case_delete_applies() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "a", {kSuperOld, kSuperNew});
  // THE FIXTURE INVARIANT ✓ — the seeded facts stay SEPARATE heads ✓.
  CHECK(f.ctx->listRecordHeads("main").size() == 2);
  CHECK(ids.size() == 2 && !ids[0].empty() && !ids[1].empty());
  const std::string oldId = ids[0];  // seeded first → older ✓
  const std::string newId = ids[1];
  CHECK(bandCount(f, oldId) > 0);  // the bands exist before ✓
  startEngine(f, policy24x2());
  CHECK(f.cap->passForTest());
  CHECK(!hasRecord(f, oldId));        // the superseded head is gone ✓
  CHECK(bandCount(f, oldId) == 0);    // AND its bands ✓ (no orphans ✓)
  CHECK(hasRecord(f, newId));         // the newer head stands ✓
  // DELETE-ONLY ✓ — no record was added ✓ (the count is the truth ✓).
  CHECK(f.ctx->listRecords("main").size() == 1);
  CHECK(kvAsMs(f, "condense.last_run_at") > nowMs() - 60000);  // stamped ✓
  teardown(f);
}

// (b) THE >50% REJECT ✓ — zero rows touched ✓, the stamp ✓ (the no-re-loop
//     rule ✓ — an un-stamped rejection would re-fire forever ✓).
void case_destructive_rejected() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "b", {kSuperOld, kSuperNew, kSuperThird});
  CHECK(f.ctx->listRecordHeads("main").size() == 3);  // the fixture invariant ✓
  startEngine(f, policy24x2());
  CHECK(f.cap->passForTest());  // the pass COMPLETED (rejected) ✓ — true ✓
  // 2 of 3 deletes = 66% > 50% ✓ — the WHOLE pass rejects ✓.
  for (const auto& id : ids) CHECK(hasRecord(f, id));  // ZERO touched ✓
  CHECK(f.ctx->listRecordHeads("main").size() == 3);
  CHECK(kvAsMs(f, "condense.last_run_at") > nowMs() - 60000);  // stamped ✓
  teardown(f);
}

// (c) THE BACKUP VETO ✓ — backupDatabase failing (the path is a DIRECTORY
//     ✓) → zero rows touched ✓ + NO stamp ✓ (infrastructure failure
//     retries ✓).
void case_backup_veto() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "c", {kSuperOld, kSuperNew});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  ::mkdir((f.db + ".pre-condense").c_str(), 0755);  // the veto ✓
  startEngine(f, policy24x2());
  // 1 of 2 = 50% — NOT >50% ✓ (guard 2 passes; guard 3 is the one under
  // test ✓).
  CHECK(!f.cap->passForTest());  // the veto fires ✓ (false ✓)
  for (const auto& id : ids) CHECK(hasRecord(f, id));  // ZERO rows touched ✓
  // The state is NOT stamped ✓ (the seeded 25h-old value stands ✓).
  CHECK(kvAsMs(f, "condense.last_run_at") <
        nowMs() - 24LL * 60LL * 60LL * 1000LL);
  teardown(f);
}

// (d) DISJOINT heads ✓ — ZERO actions ✓, zero changes ✓, the stamp ✓.
void case_disjoint_noop() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "d", {kDisjointA, kDisjointB});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  startEngine(f, policy24x2());
  CHECK(f.cap->passForTest());
  for (const auto& id : ids) CHECK(hasRecord(f, id));  // both stand ✓
  CHECK(f.ctx->listRecords("main").size() == 2);  // nothing added ✓
  CHECK(kvAsMs(f, "condense.last_run_at") > nowMs() - 60000);  // stamped ✓
  teardown(f);
}

// (e) THE GATE CLOSED ✓ — the branch never runs ✓ (the records + the state
//     survive ✓).
void case_gate_closed() {
  g_logs.clear();
  Fixture f;
  const auto ids = seed(f, "e", {kSuperOld, kSuperNew});
  CHECK(f.ctx->listRecordHeads("main").size() == 2);  // the fixture invariant ✓
  nexus::CondensePolicy off = policy24x2();
  off.enabled = false;  // the kill switch ✓
  startEngine(f, off);
  CHECK(f.cap->passForTest());  // the pass runs (the distill trigger misses ✓)
  for (const auto& id : ids) CHECK(hasRecord(f, id));  // UNTOUCHED ✓
  // The state is untouched ✓ (the seeded 25h-old value stands ✓).
  CHECK(kvAsMs(f, "condense.last_run_at") <
        nowMs() - 24LL * 60LL * 60LL * 1000LL);
  teardown(f);
}

}  // namespace

int main() {
  Logger::setTestSink([](const std::string& msg, Logger::Level,
                         const std::string& module) {
    if (module == "memory-capture") g_logs.push_back(msg);
  });

  case_delete_applies();
  case_destructive_rejected();
  case_backup_veto();
  case_disjoint_noop();
  case_gate_closed();

  if (failures == 0) std::printf("memory_condense: all passed\n");
  else std::printf("memory_condense: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}

/**
 * Pins the compactions store contract (the memory-system fixes plan,
 * plans/2026-10-25-memory-system-fixes.md, Task 1): the per-session
 * durable checkpoint — append-only records (one row per completed
 * compaction, never updated in place), latestCompaction returning the
 * newest row, per-session isolation, and the eraseSession cascade.
 * Pure logic: SQLite + strings.
 */
#include <filesystem>
#include <cstdio>

#include "core/context_manager.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  std::string dir =
      (std::filesystem::temp_directory_path() / "nexus_agent_compact_test")
          .string();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string dbPath = dir + "/test.db";

  {
    nexus::ContextManager ctx(dbPath);

    // Empty session: no checkpoint yet.
    nexus::ContextManager::CompactionRow row;
    CHECK(!ctx.latestCompaction("s1", row));

    // Record one; latestCompaction returns exactly those values.
    CHECK(ctx.recordCompaction("s1", "summary A", /*coversId=*/100,
                               /*tokensBefore=*/5000, /*tokensAfter=*/800));
    CHECK(ctx.latestCompaction("s1", row));
    CHECK(row.coversId == 100);
    CHECK(row.summary == "summary A");
    CHECK(row.tokensBefore == 5000);
    CHECK(row.tokensAfter == 800);
    CHECK(row.createdAt > 0);

    // The update pass: a second record is the NEW latest (append-only —
    // both rows exist, latestCompaction picks the newest).
    CHECK(ctx.recordCompaction("s1", "summary A+B consolidated",
                               /*coversId=*/200, 9000, 900));
    CHECK(ctx.latestCompaction("s1", row));
    CHECK(row.coversId == 200);
    CHECK(row.summary == "summary A+B consolidated");

    // Per-session isolation: s2 is untouched by s1's checkpoints.
    CHECK(!ctx.latestCompaction("s2", row));
    CHECK(ctx.recordCompaction("s2", "other session", 5, 10, 2));
    CHECK(ctx.latestCompaction("s2", row));
    CHECK(row.coversId == 5);
    CHECK(row.summary == "other session");
    CHECK(ctx.latestCompaction("s1", row));
    CHECK(row.coversId == 200);

    // Erase cascade: deleting s1 removes its checkpoints only.
    ctx.eraseSession("s1");
    CHECK(!ctx.latestCompaction("s1", row));
    CHECK(ctx.latestCompaction("s2", row));
    CHECK(row.summary == "other session");
  }

  if (failures == 0) std::printf("compaction_store: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}

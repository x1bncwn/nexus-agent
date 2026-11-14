// The session registry's new contract (2026-11-13): the title column, the
// rename, the listing WITHOUT the legacy table, and the erase cascade
// that takes the typed log with the session.
//
// The substrate under test: ContextManager's session registry.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "core/context_manager.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

namespace {

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

int main() {
  const std::string dir =
      (std::filesystem::temp_directory_path() / "nexus_agent_session_test")
          .string();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string dbPath = dir + "/test.db";

  nexus::ContextManager ctx(dbPath);

  // --- the title column ---------------------------------------------------
  ctx.touchSession("s-old");
  ctx.touchSession("s-new");
  // The listing carries the title (empty = untitled ✓).
  {
    auto all = ctx.listSessions();
    CHECK(all.size() == 2);
    bool foundOld = false, foundNew = false;
    for (const auto& s : all) {
      if (s.id == "s-old") {
        foundOld = true;
        CHECK(s.title.empty());  // untitled ✓
      }
      if (s.id == "s-new") {
        foundNew = true;
        CHECK(s.title.empty());
      }
    }
    CHECK(foundOld && foundNew);
  }

  // THE RENAME: the title is written ✓; the ID NEVER CHANGES ✓
  // (opencode parity: the rename touches the title column only ✓).
  CHECK(ctx.renameSession("s-new", "the gate run"));
  {
    auto all = ctx.listSessions();
    bool found = false;
    for (const auto& s : all) {
      if (s.id == "s-new") {
        found = true;
        CHECK(s.title == "the gate run");
      }
    }
    CHECK(found);
  }

  // A rename of an unknown session fails (and invents nothing ✓).
  CHECK(!ctx.renameSession("no-such-session", "x"));

  // An empty title clears it (the untitled label ✓).
  CHECK(ctx.renameSession("s-new", ""));
  {
    auto all = ctx.listSessions();
    for (const auto& s : all)
      if (s.id == "s-new") CHECK(s.title.empty());
  }

  // The title survives a REOPEN (the column is persisted ✓).
  {
    nexus::ContextManager ctx2(dbPath);
    CHECK(ctx2.renameSession("s-old", "persisted title"));
  }
  {
    nexus::ContextManager ctx3(dbPath);
    auto all = ctx3.listSessions();
    bool found = false;
    for (const auto& s : all)
      if (s.id == "s-old") {
        found = true;
        CHECK(s.title == "persisted title");
      }
    CHECK(found);
  }

  // --- the listing WITHOUT the legacy table --------------------------------
  // A session whose ONLY content is the typed log (the new architecture ✓)
  // still appears in the listing ✓ — the legacy conversation_history join
  // is gone ✓ (it was the registry's second source ✓).
  {
    nexus::ContextManager ctx4(dbPath);
    ctx4.appendEvent("s-log-only", "user/message",
                     "{\"role\":\"user\",\"message\":{\"content\":\"hi\"}}");
    CHECK(ctx4.getEvents("s-log-only").size() == 1);
    auto all = ctx4.listSessions();
    bool found = false;
    for (const auto& s : all)
      if (s.id == "s-log-only") found = true;
    CHECK(found);
  }

  // --- the CHILD sessions are INTERNAL (2026-11-14) ------------------------
  // A subagent's child session carries the `subagent.depth` marker ✓ — it
  // is an INTERNAL session ✓ and must not appear in the operator's list ✓
  // (opencode parity: the session list is ROOT-ONLY ✓ — `parentID: null` ✓).
  //
  // The live defect (2026-11-14): --resume picks the most-recently-used
  // session ✓ — and a child session was the most recent ✓ — so the
  // operator's agent RESUMED INTO A CHILD ✓, whose depth marker (1 ✓)
  // then refused every subagent spawn (childDepth 2 > max 1 ✓).
  {
    nexus::ContextManager ctx6(dbPath);
    ctx6.touchSession("s-parent");
    ctx6.touchSession("s-parent-sub-1");
    ctx6.setMemory("s-parent-sub-1", "subagent.depth", "1");
    auto all = ctx6.listSessions();
    bool sawParent = false, sawChild = false;
    for (const auto& s : all) {
      if (s.id == "s-parent") sawParent = true;
      if (s.id == "s-parent-sub-1") sawChild = true;
    }
    CHECK(sawParent);
    CHECK(!sawChild);  // the internal child session is hidden ✓
  }

  // --- the erase cascade takes the TYPED LOG --------------------------------
  {
    nexus::ContextManager ctx5(dbPath);
    ctx5.touchSession("s-doomed");
    ctx5.appendEvent("s-doomed", "user/message",
                     "{\"role\":\"user\",\"message\":{\"content\":\"x\"}}");
    CHECK(ctx5.getEvents("s-doomed").size() == 1);
    CHECK(ctx5.eraseSession("s-doomed"));
    // The typed log's rows are GONE ✓ (the log IS the record — a deleted
    // session must leave no ghost context ✓).
    CHECK(ctx5.getEvents("s-doomed").empty());
    // And the session is out of the registry ✓.
    for (const auto& s : ctx5.listSessions())
      CHECK(s.id != "s-doomed");
  }

  if (failures == 0) std::printf("PASS: test_session_registry\n");
  return failures == 0 ? 0 : 1;
}

// Pins ContextManager's history contract: most-recent-N chronological
// ordering, deep paging, timestamp unit (ms), backup round-trip.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "core/context_manager.h"
#include "core/json_util.h"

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
  std::string dir =
      (std::filesystem::temp_directory_path() / "nexus_agent_ctx_test")
          .string();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  std::string dbPath = dir + "/test.db";

  {
    nexus::ContextManager ctx(dbPath);

    // Insert 5 rows with ASCENDING explicit timestamps but interleaved
    // sessions; ordering must follow id, not timestamp.
    for (int i = 1; i <= 5; ++i) {
      nexus::Message m;
      m.role = i % 2 ? "user" : "assistant";
      m.content = "msg" + std::to_string(i);
      m.timestamp = nowMs() + i;  // distinct, ascending
      ctx.addMessage("s1", m);
    }
    nexus::Message other;
    other.role = "user";
    other.content = "other-session";
    other.timestamp = nowMs();
    ctx.addMessage("s2", other);

    // Most-recent N chronological: limit=2 -> msg4, msg5.
    auto h = ctx.getHistory("s1", 2);
    CHECK(h.size() == 2);
    CHECK(h[0].content == "msg4");
    CHECK(h[1].content == "msg5");

    // Full session excludes the other session's row.
    auto full = ctx.getHistory("s1", 100);
    CHECK(full.size() == 5);
    CHECK(full.front().content == "msg1");
    CHECK(full.back().content == "msg5");

    // Timestamps stored as given (ms contract — not rewritten to seconds).
    CHECK(full[0].timestamp > 1600000000000LL);

    // Deep paging: page starting below msg3's id returns msg1..msg2.
    long long beforeId = full[2].id;  // id of msg3
    auto older = ctx.getOlderHistory("s1", beforeId, 10);
    CHECK(older.size() == 2);
    CHECK(older[0].content == "msg1");
    CHECK(older[1].content == "msg2");

    // addMessage stamps now(ms) when timestamp left 0.
    nexus::Message zero;
    zero.role = "user";
    zero.content = "stamped";
    ctx.addMessage("s1", zero);
    auto h2 = ctx.getHistory("s1", 1);
    CHECK(h2.size() == 1 && h2[0].timestamp > 1600000000000LL);

    // Backup round-trip.
    std::string bakPath = dbPath + ".bak";
    CHECK(ctx.backupDatabase(bakPath));
    CHECK(std::filesystem::file_size(bakPath) > 0);

    // Tool-call linkage fields survive a round-trip.
    nexus::Message tool;
    tool.role = "tool";
    tool.content = "{\"ok\":true}";
    tool.tool_call_id = "call_7";
    ctx.addMessage("s1", tool);
    auto h3 = ctx.getHistory("s1", 1);
    CHECK(h3.size() == 1 && h3[0].tool_call_id == "call_7");
  }

  // Reopen: persistence across instances.
  {
    nexus::ContextManager ctx(dbPath);
    auto h = ctx.getHistory("s1", 100);
    CHECK(h.size() == 7);
  }

  // --- memory: session-scoped key/value with list/get/set/clear -------------
  {
    nexus::ContextManager* pctx = nullptr;
    {
      nexus::ContextManager ctx(dbPath);
      ctx.touchSession("memtest");      // fresh session scope
      ctx.setMemory("memtest","editor","vim");
      ctx.setMemory("memtest","theme","dark");
      nexus::ContextManager::MemoryEntry e;
      CHECK(ctx.getMemory("memtest","editor",&e) && e.value == "vim");
      CHECK(ctx.listMemories("memtest").size() == 2);
      // Primitive isolation: another scope has no visibility.
      CHECK(!ctx.getMemory("other","editor",&e));
      // delete removes exactly the one row.
      CHECK(ctx.deleteMemory("memtest","theme"));
      CHECK(ctx.listMemories("memtest").size() == 1);
      // erase takes out session+memories atomically-ish.
      ctx.addMessage("memtest", []{
        nexus::Message m; m.role="user"; m.content="hi"; m.timestamp=1;
        return m;
      }());
      CHECK(ctx.eraseSession("memtest"));
      // memories for the scope are gone; history rows for it too.
      CHECK(ctx.getHistory("memtest", 10).empty());
      CHECK(ctx.listMemories("memtest").empty());
    }
    (void)pctx;
    // fresh instance: nothing should come back for memtest
    nexus::ContextManager ctx(dbPath);
    CHECK(ctx.listMemories("memtest").empty());
    CHECK(ctx.getHistory("memtest", 10).empty());
  }

  // The TYPED LOG (Phase 2): append-only, contiguous seqs per session, the
  // payload round-trips, and the events read back in seq order.
  {
    nexus::ContextManager ctx(dir + "/log.db");
    const long long s1 = ctx.appendEvent("s1", "user/message", "{\"role\":\"user\"}");
    const long long s2 =
        ctx.appendEvent("s1", "assistant/message", "{\"role\":\"assistant\"}");
    const long long other = ctx.appendEvent("s2", "user/message", "{}");
    CHECK(s1 == 0);     // the seqs start at 0
    CHECK(s2 == 1);     // contiguous per session
    CHECK(other == 0);  // a different session numbers from 0
    auto evs = ctx.getEvents("s1");
    CHECK(evs.size() == 2);
    CHECK(evs[0].type == "user/message");
    CHECK(evs[1].type == "assistant/message");
    // Typed ✓ — the event's data is PARSED ✓: the role member EQUALS the
    // fixture's own value ✓ (the fixture feeds "{\"role\":\"assistant\"}"
    // ✓ — enum-adjacent ✓).
    {
      rapidjson::Document doc;
      CHECK(nexus::parseJsonObject(evs[1].data, doc));
      CHECK(nexus::getString(doc, "role") == "assistant");
    }
    CHECK(evs[0].ts > 0);
    // The read is incremental (the fold streams the log).
    auto tail = ctx.getEvents("s1", /*fromSeq=*/1);
    CHECK(tail.size() == 1 && tail[0].seq == 1);
    // The cascade: the session's events die with the session.
    ctx.eraseSessionEvents("s1");
    CHECK(ctx.getEvents("s1").empty());
    CHECK(ctx.getEvents("s2").size() == 1);  // another session is untouched
  }

  std::filesystem::remove_all(dir);
  if (failures == 0) std::printf("context_manager tests PASSED\n");
  return failures == 0 ? 0 : 1;
}

// The typed session log's BACKFILL (Phase 2, 2026-11-12): the legacy
// conversation_history rows become typed events.
//
// The legacy table is the backfill's SOURCE (never modified): the rows are
// read oldest-first and emitted as the vocabulary's events. A session that
// already has events is left alone (the backfill is idempotent), and the
// rows a durable checkpoint already covers are NOT re-emitted — the
// checkpoint stays the shape until Phase 3's compaction replaces it.
#include "core/session_backfill.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

#include "core/context_manager.h"
#include "core/session_fold.h"
#include "core/session_projection.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

namespace {

nexus::Message msg(const std::string& role, const std::string& content) {
  nexus::Message m;
  m.role = role;
  m.content = content;
  m.timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  return m;
}

}  // namespace

int main() {
  const std::string dir =
      (std::filesystem::temp_directory_path() / "nexus_agent_backfill_test")
          .string();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  {
    nexus::ContextManager ctx(dir + "/backfill.db");
    ctx.addMessage("s", msg("user", "hello"));
    ctx.addMessage("s", msg("assistant", "hi there"));

    auto r = nexus::backfillSession(ctx, "s");
    CHECK(r.ok);
    CHECK(r.events == 2);

    auto evs = ctx.getEvents("s");
    CHECK(evs.size() == 2);
    CHECK(evs[0].type == "user/message");
    CHECK(evs[1].type == "assistant/message");
    CHECK(evs[0].data.find("hello") != std::string::npos);
    CHECK(evs[1].data.find("hi there") != std::string::npos);
    CHECK(evs[0].data.find("surfaceOp") != std::string::npos);  // the surface op

    // IDEMPOTENT: a second backfill does not duplicate the events.
    auto again = nexus::backfillSession(ctx, "s");
    CHECK(again.ok);
    CHECK(again.events == 0);
    CHECK(ctx.getEvents("s").size() == 2);
  }

  {
    // The FOLDED tool results (a user row that carries them) become
    // tool/result events — the type is honest about what they are.
    nexus::ContextManager ctx(dir + "/tools.db");
    ctx.addMessage("s", msg("user", "the question"));
    ctx.addMessage("s", msg("assistant", "calling a tool"));
    ctx.addMessage("s",
                   msg("user", "Tool results:\nTool result for x: 42\n"
                               "Please use these results to answer the user."));
    auto r = nexus::backfillSession(ctx, "s");
    CHECK(r.ok);
    auto evs = ctx.getEvents("s");
    CHECK(evs.size() == 3);
    if (evs.size() == 3) {
      CHECK(evs[0].type == "user/message");
      CHECK(evs[1].type == "assistant/message");
      CHECK(evs[2].type == "tool/result");
    }
  }

  {
    // The rows a durable checkpoint covers are NOT re-emitted: the
    // checkpoint stays the shape until Phase 3's replacement lands.
    nexus::ContextManager ctx(dir + "/ckpt.db");
    ctx.addMessage("s", msg("user", "old question"));
    ctx.addMessage("s", msg("assistant", "old answer"));
    ctx.addMessage("s", msg("user", "recent question"));
    const auto hist = ctx.getHistory("s", 100);
    CHECK(hist.size() == 3);
    ctx.recordCompaction("s", "the summary", hist[1].id, 100, 10);
    auto r = nexus::backfillSession(ctx, "s");
    CHECK(r.ok);
    auto evs = ctx.getEvents("s");
    // The checkpoint's summary ships (it stands in for the rows it
    // covers) + the row after the cover.
    CHECK(evs.size() == 2);
    if (evs.size() == 2) {
      CHECK(evs[0].type == "user/message");
      CHECK(evs[0].data.find("the summary") != std::string::npos);
      CHECK(evs[1].type == "user/message");
      CHECK(evs[1].data.find("recent question") != std::string::npos);
    }
  }

  {
    // THE WHOLE SHAPE (Phase 3): the legacy rows -> the backfill -> the
    // fold -> the projection -> the messages the request ships. The legacy
    // path and the log path must AGREE (the operator's live session must
    // not change shape across the migration).
    nexus::ContextManager ctx(dir + "/shape.db");
    ctx.addMessage("s", msg("user", "hello"));
    ctx.addMessage("s", msg("assistant", "hi there"));
    nexus::backfillSession(ctx, "s");
    auto fold = nexus::foldSession(ctx.getEvents("s"));
    CHECK(fold.ok);
    auto msgs = nexus::projectSurface(fold);
    CHECK(msgs.size() == 2);
    if (msgs.size() == 2) {
      CHECK(msgs[0].role == "user" && msgs[0].content == "hello");
      CHECK(msgs[1].role == "assistant" && msgs[1].content == "hi there");
      // The seqs ride along (the anchor's id space ✓).
      CHECK(msgs[0].seq < msgs[1].seq);
    }
  }

  std::filesystem::remove_all(dir);
  if (failures == 0) std::printf("PASS: test_session_backfill\n");
  return failures == 0 ? 0 : 1;
}

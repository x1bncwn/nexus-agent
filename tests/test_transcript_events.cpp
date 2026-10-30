// Pins the transcript_events record/replay contract (plan C,
// plans/2026-10-21-plan-c-resume-replay.md): seq is gap-free and
// chronological per session, payloads round-trip VERBATIM (opaque to
// this layer — main.cpp owns the JSON field contract), eraseSession
// cascades the table, and a session with no rows reads back empty (the
// pre-table coarse-replay path). Pure logic: SQLite + string payloads.
#include <chrono>
#include <cstdio>
#include <filesystem>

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

/// Realistic JSON-object payloads — the shapes main.cpp will record.
/// Opaque here: the round-trip must be byte-for-byte, whatever the JSON.
const char* kLine = "{\"who\":\"you\",\"text\":\"hello\"}";
const char* kStart =
    "{\"name\":\"shell\",\"arg\":\"cmake --build build\"}";
const char* kEnd =
    "{\"name\":\"shell\",\"preview\":\"ok\",\"bytes\":2,\"more_lines\":0,"
    "\"is_error\":false}";
const char* kThought =
    "{\"title\":\"planning\",\"body\":\"step one then step two\"}";

}  // namespace

int main() {
  std::string dir =
      (std::filesystem::temp_directory_path() / "nexus_agent_txev_test")
          .string();
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string dbPath = dir + "/test.db";

  // --- record + read-back round-trip ----------------------------------------
  {
    nexus::ContextManager ctx(dbPath);

    // Pre-table session: no rows reads back empty.
    CHECK(ctx.getTranscriptEvents("s1").empty());

    ctx.recordTranscriptEvent("s1", "line", kLine);
    ctx.recordTranscriptEvent("s1", "tool_start", kStart);
    ctx.recordTranscriptEvent("s1", "tool_end", kEnd);
    ctx.recordTranscriptEvent("s1", "thought_settled", kThought);
    // Two more lines: seq must CONTINUE (no restart at 0).
    ctx.recordTranscriptEvent("s1", "line", kLine);
    ctx.recordTranscriptEvent("s1", "line", kLine);

    auto evs = ctx.getTranscriptEvents("s1");
    CHECK(evs.size() == 6);
    // Gap-free chronological seq: 0..5 in order.
    for (size_t i = 0; i < evs.size(); ++i)
      CHECK(evs[i].seq == (long long)i);
    CHECK(evs[0].kind == "line");
    CHECK(evs[1].kind == "tool_start");
    CHECK(evs[2].kind == "tool_end");
    CHECK(evs[3].kind == "thought_settled");
    CHECK(evs[4].kind == "line");
    // Payloads round-trip VERBATIM.
    CHECK(evs[1].payload == kStart);
    CHECK(evs[2].payload == kEnd);
    CHECK(evs[3].payload == kThought);
    // ts is stamped (epoch ms).
    CHECK(evs[0].ts > 1600000000000LL);

    // Session isolation: another session's rows never leak in, and its
    // seq counter is independent.
    ctx.recordTranscriptEvent("s2", "line", kLine);
    auto s2 = ctx.getTranscriptEvents("s2");
    CHECK(s2.size() == 1);
    CHECK(s2[0].seq == 0);
    CHECK(ctx.getTranscriptEvents("s1").size() == 6);
  }

  // --- persistence across instances -----------------------------------------
  {
    nexus::ContextManager ctx(dbPath);
    auto evs = ctx.getTranscriptEvents("s1");
    CHECK(evs.size() == 6);
    CHECK(evs[5].seq == 5);
    // Recording after a reopen continues the sequence — no dup PK, no reset.
    ctx.recordTranscriptEvent("s1", "line", kLine);
    auto evs2 = ctx.getTranscriptEvents("s1");
    CHECK(evs2.size() == 7);
    CHECK(evs2[6].seq == 6);
  }

  // --- eraseSession cascades transcript_events -------------------------------
  {
    nexus::ContextManager ctx(dbPath, "protected-live");
    ctx.recordTranscriptEvent("protected-live", "line", kLine);
    // The protected (live) session refuses the erase — replay rows for a
    // live session can never be orphaned by the UI's own delete flow.
    CHECK(!ctx.eraseSession("protected-live"));
    CHECK(ctx.getTranscriptEvents("protected-live").size() == 1);

    CHECK(ctx.eraseSession("s1"));
    CHECK(ctx.getTranscriptEvents("s1").empty());
    // Other sessions untouched.
    CHECK(ctx.getTranscriptEvents("s2").size() == 1);
  }

  std::filesystem::remove_all(dir);
  if (failures == 0)
    std::printf("transcript_events tests PASSED\n");
  return failures == 0 ? 0 : 1;
}

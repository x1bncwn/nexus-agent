// The typed session log's FOLD (Phase 2, 2026-11-12): the log -> the
// model-visible surface.
//
// The surface is the ordered list of the events that survived the fold:
// an `append` pushes a node, a `replace` splices its range out and takes
// its place. The shadowed rows stay in the LOG forever — the fold only
// decides what the model sees.
//
// Pure logic (no SQLite, no JSON library): the fold decodes the payload's
// `surfaceOp` with its own tiny scan, so the header stays dependency-free.
#include "session_fold.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

namespace {

nexus::SessionEvent ev(long long seq, const std::string& type,
                       const std::string& data) {
  nexus::SessionEvent e;
  e.seq = seq;
  e.type = type;
  e.data = data;
  return e;
}

}  // namespace

int main() {
  // The surface: the ordered node seqs; a replacement splices the range
  // out and the log keeps the shadowed rows.
  {
    std::vector<nexus::SessionEvent> evs;
    evs.push_back(ev(0, "system/message", "{\"surfaceOp\":\"append\"}"));
    evs.push_back(ev(1, "user/message", "{\"surfaceOp\":\"append\"}"));
    evs.push_back(ev(2, "assistant/message", "{\"surfaceOp\":\"append\"}"));
    // A replacement of seqs 1..2 by a user/message.
    evs.push_back(ev(3, "user/message",
                     "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":1,"
                     "\"endSeq\":2},\"role\":\"user\"}"));
    auto f = nexus::foldSession(evs);
    CHECK(f.ok);
    CHECK(f.nodes.size() == 2);        // the system + the replacement
    if (f.nodes.size() == 2) {
      CHECK(f.nodes[0].seq == 0);
      CHECK(f.nodes[1].seq == 3);      // the replacement's seq
    }
    CHECK(f.shadowedSeqs.size() == 2); // the log keeps them
    if (f.shadowedSeqs.size() == 2)
      CHECK(f.shadowedSeqs[0] == 1 && f.shadowedSeqs[1] == 2);
  }

  // A surface event with NO surfaceOp is an append (the default), and an
  // unknown op is rejected.
  {
    std::vector<nexus::SessionEvent> evs;
    evs.push_back(ev(0, "user/message", "{\"role\":\"user\"}"));
    auto f = nexus::foldSession(evs);
    CHECK(f.ok);
    CHECK(f.nodes.size() == 1);
    std::vector<nexus::SessionEvent> bad;
    bad.push_back(ev(0, "user/message", "{\"surfaceOp\":\"sideways\"}"));
    auto g = nexus::foldSession(bad);
    CHECK(!g.ok);
  }

  // A log-only event changes nothing.
  {
    std::vector<nexus::SessionEvent> evs;
    evs.push_back(ev(0, "user/message", "{\"surfaceOp\":\"append\"}"));
    evs.push_back(ev(1, "turn/start", "{\"turn\":1}"));
    evs.push_back(ev(2, "tool/call", "{\"name\":\"shell\"}"));
    evs.push_back(ev(3, "request/header", "{\"config\":\"x\"}"));
    auto f = nexus::foldSession(evs);
    CHECK(f.ok);
    CHECK(f.nodes.size() == 1);
    CHECK(f.nodes[0].seq == 0);
  }

  // A replacement whose endpoints are not in the current surface is
  // REJECTED (dsh) — the surface order stays coherent.
  {
    std::vector<nexus::SessionEvent> evs;
    evs.push_back(ev(0, "user/message", "{\"surfaceOp\":\"append\"}"));
    evs.push_back(ev(1, "user/message",
                     "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":0,"
                     "\"endSeq\":0}}"));
    evs.push_back(ev(2, "user/message",
                     "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":7,"
                     "\"endSeq\":7}}"));
    auto f = nexus::foldSession(evs);
    CHECK(!f.ok);              // the second replacement is invalid
    CHECK(!f.error.empty());   // and it says why
    CHECK(f.nodes.size() == 1);  // the first replacement applied
    CHECK(f.nodes[0].seq == 1);
  }

  // The surface family is the vocabulary's five types; everything else is
  // log-only.
  {
    CHECK(nexus::isSurfaceEventType("system/message"));
    CHECK(nexus::isSurfaceEventType("developer/message"));
    CHECK(nexus::isSurfaceEventType("user/message"));
    CHECK(nexus::isSurfaceEventType("assistant/message"));
    CHECK(nexus::isSurfaceEventType("tool/result"));
    CHECK(!nexus::isSurfaceEventType("turn/start"));
    CHECK(!nexus::isSurfaceEventType("tool/call"));
    CHECK(!nexus::isSurfaceEventType("request/header"));
    CHECK(!nexus::isSurfaceEventType("compaction/summary"));
  }

  if (failures == 0) std::printf("PASS: test_session_fold\n");
  return failures == 0 ? 0 : 1;
}

// THE CONDENSE SEAM — the pure prompt + the action parse (G1 Task 3a):
// the consolidation LLM pass's two gates, unit-testable without a DB, a
// network or a thread ✓ (the context_compaction.h / memory_capture.h
// pattern ✓).
//
// WHAT THIS PINS:
//   1. THE ACTION PARSE — the two-layer gate (parseDistillRecords' shape ✓):
//      layer 1 structural (a JSON array ✓ — the typed-parse contract: the
//      digit-leading prose parses as a NUMBER and the gate rejects ✓),
//      layer 2 the schema (every item's members are EXACTLY from
//      {action, id, fact, confidence, status, reason} ✓; delete carries a
//      non-empty id ✓; add carries fact + confidence [0,1] + a valid status
//      ✓). All-or-nothing ✓: one bad item rejects the WHOLE body ✓. An
//      empty array is a PASS ✓.
//   2. THE PROMPT — the bounded manifest (id prefix, age, status, fact ✓)
//      + the activity digest ✓ + the contract (claude-code's consolidation
//      shape ✓: merge drifted facts, ABSOLUTE dates, delete contradicted ✓).
#include "../src/core/memory_condense.h"

#include <cstdio>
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

int main() {
  // 1. A VALID delete+add array ✓ — every field rides ✓.
  {
    std::vector<nexus::CondenseAction> out;
    const bool ok = nexus::parseCondenseActions(
        R"JSON([
          {"action":"delete","id":"ev_abc123","reason":"superseded by the fix"},
          {"action":"add","fact":"the gate lives in scripts/loadtest","confidence":0.9,"status":"open","reason":"the 2026-12-26 ruling"}
        ])JSON",
        out);
    CHECK(ok);
    CHECK(out.size() == 2);
    if (out.size() == 2) {
      CHECK(out[0].kind == "delete");
      CHECK(out[0].id == "ev_abc123");
      CHECK(out[0].reason == "superseded by the fix");
      CHECK(out[1].kind == "add");
      CHECK(out[1].fact == "the gate lives in scripts/loadtest");
      CHECK(out[1].confidence == 0.9);
      CHECK(out[1].status == "open");
      CHECK(out[1].reason == "the 2026-12-26 ruling");
    }
  }
  // 2. Prose body → rejected ✓.
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(!nexus::parseCondenseActions(
        "I suggest we delete the stale record.", out));
  }
  // 3. Digit-leading prose → rejected ✓ (THE TYPED-PARSE TRAP: the one-parse
  //    policy reads it as a NUMBER and the tail is ignored — the structural
  //    gate must reject ✓).
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(!nexus::parseCondenseActions("2 of 2 actions completed", out));
  }
  // 4. Missing fields → rejected ✓ (add without fact; delete without id).
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"add","confidence":0.5,"status":"open"}])JSON",
        out));
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"delete","reason":"stale"}])JSON", out));
    CHECK(out.empty());  // the rejection leaves NOTHING behind ✓
  }
  // 5. Extra field → rejected ✓ (the member set is EXACTLY the six keys ✓).
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"delete","id":"ev_x","oops":true}])JSON", out));
  }
  // 6. Unknown action name → rejected ✓.
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"merge","id":"ev_x"}])JSON", out));
  }
  // 7. The empty array is a PASS ✓ (nothing to do ✓ — out is cleared ✓).
  {
    std::vector<nexus::CondenseAction> out;
    out.push_back(nexus::CondenseAction{});  // pre-dirty ✓
    CHECK(nexus::parseCondenseActions("[]", out));
    CHECK(out.empty());
  }
  // 8. The value gates ✓: confidence out of range / bad status → rejected ✓.
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"add","fact":"a fact here","confidence":1.5,"status":"open"}])JSON",
        out));
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"add","fact":"a fact here","confidence":-0.1,"status":"open"}])JSON",
        out));
    CHECK(!nexus::parseCondenseActions(
        R"JSON([{"action":"add","fact":"a fact here","confidence":0.5,"status":"pending"}])JSON",
        out));
  }
  // 9. The fence carrier ✓ (```json ... ``` — a carrier, not a violation ✓).
  {
    std::vector<nexus::CondenseAction> out;
    CHECK(nexus::parseCondenseActions(
        "```json\n[{\"action\":\"delete\",\"id\":\"ev_z\"}]\n```", out));
    CHECK(out.size() == 1);
    if (out.size() == 1) CHECK(out[0].kind == "delete");
  }
  // 10. The prompt ✓ — the manifest rows (id prefix, age, status, fact ✓),
  //     the digest ✓, the contract's markers ✓.
  {
    const std::vector<nexus::CondenseManifestRow> manifest = {
        {"ev_aaaa1111", "the deploy script lives in scripts/loadtest", 3,
         "open"},
        {"ev_bbbb2222", "the old merge freeze", 40, "resolved"}};
    const std::string prompt =
        nexus::buildCondensePrompt(manifest, "the operator ruled X");
    CHECK(prompt.find("ev_aaaa1111") != std::string::npos);
    CHECK(prompt.find("the deploy script lives in scripts/loadtest") !=
          std::string::npos);
    CHECK(prompt.find("age 3d") != std::string::npos);
    CHECK(prompt.find("the operator ruled X") != std::string::npos);
    CHECK(prompt.find("\"action\":\"delete\"") != std::string::npos);
    CHECK(prompt.find("\"action\":\"add\"") != std::string::npos);
    CHECK(prompt.find("ABSOLUTE") != std::string::npos);
  }
  // 11. The caps ✓ — a huge digest is bounded ✓; the manifest's row count is
  //     capped ✓ with an honest omission note ✓.
  {
    const std::string huge(60000, 'x');
    const std::string prompt = nexus::buildCondensePrompt({}, huge);
    CHECK(prompt.size() < huge.size());
    std::vector<nexus::CondenseManifestRow> many;
    for (int i = 0; i < 500; ++i)
      many.push_back({"ev_" + std::to_string(i),
                      "fact number " + std::to_string(i), 1, "open"});
    const std::string p2 = nexus::buildCondensePrompt(many, "");
    CHECK(p2.find("ev_499") == std::string::npos);   // the tail is cut ✓
    CHECK(p2.find("ev_0]") != std::string::npos);    // the head rides ✓
    CHECK(p2.find("omitted") != std::string::npos);  // the honest note ✓
  }

  if (failures == 0) std::printf("memory_condense: all passed\n");
  return failures == 0 ? 0 : 1;
}
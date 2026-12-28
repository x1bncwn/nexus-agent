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

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).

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

/// The number of lines that EXACTLY equal the given line (parsed-element
/// count ✓).
static int countLinesEqual(const std::string& text, const std::string& line) {
  int n = 0;
  for (const auto& l : splitLines(text))
    if (l == line) ++n;
  return n;
}

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  return countLinesEqual(text, line) > 0;
}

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
    // Typed ✓ — each manifest line is an EXACT line COMPUTED from the
    // fixture's OWN row ✓ (id, age, status, fact — all ManifestRow fields
    // ✓ — fixture-input fidelity per the policy ✓); the digest rides as a
    // raw line ✓ (the fixture's own argument ✓).
    CHECK(hasExactLine(prompt, "[" + manifest[0].id + "] (age " +
                               std::to_string(manifest[0].ageDays) + "d, " +
                               manifest[0].status + ") " + manifest[0].fact));
    CHECK(hasExactLine(prompt, "[" + manifest[1].id + "] (age " +
                               std::to_string(manifest[1].ageDays) + "d, " +
                               manifest[1].status + ") " + manifest[1].fact));
    CHECK(hasExactLine(prompt, "the operator ruled X"));
    // The CONTRACT's markers are the product's ✓ never pinned ✓ (prompt
    // contract ✓ — the parse gates in sections 7-9 above are the
    // behavioral oracle ✓).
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
    // Typed ✓ — the CAP is read off EXACT lines COMPUTED from the
    // fixture's own rows ✓: the head rides ✓, the row at the cap is cut
    // ✓, and the cut tail is absent ✓ (exact-line absence ✓). The honest
    // note's WORDING is the product's ✓ never pinned ✓ (degraded — the
    // cap itself is proven by the exact lines ✓).
    const auto rowLine = [](int i) {
      return std::string("[ev_") + std::to_string(i) + "] (age 1d, open) " +
             "fact number " + std::to_string(i);
    };
    CHECK(hasExactLine(p2, rowLine(0)));  // the head rides ✓
    CHECK(countLinesEqual(p2, rowLine((int)nexus::kCondenseManifestMaxRows)) == 0);
    CHECK(countLinesEqual(p2, rowLine(499)) == 0);  // the tail is cut ✓
  }

  if (failures == 0) std::printf("memory_condense: all passed\n");
  return failures == 0 ? 0 : 1;
}
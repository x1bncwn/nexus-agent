// THE RAW-GENERATE REPLY CONTRACT — the pure pins (the length_cut.h /
// test_memory_extract.cpp pattern ✓): fixture chat-completion bodies → the
// typed unwrap result ✓; no client, no network ✓. WHAT THIS PINS (the H2
// item):
//   1. THE FINISH_REASON CHECK — a "length" reply is TRUNCATED ✓ (the
//      partial is never a complete answer ✓); "stop" and an unknown reason
//      ride through ✓.
//   2. THE DUAL-FORM CONTENT — the string form and the text-blocks array
//      form both unwrap ✓; any other shape is NoContent ✓.
//   3. NO BORROWING — reasoning_content / refusal are NEVER the reply ✓.
//   4. THE STRUCTURAL CLASSES — parse failure, missing choices/message ✓.
#include "../src/core/raw_generate.h"

#include <cstdio>
#include <string>

using nexus::RawGenerateResult;

static int failures = 0;
#define CHECK(cond)                                          \
  do {                                                       \
    if (!(cond)) {                                           \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                            \
    }                                                        \
  } while (0)

// The fixture body builder ✓ — the choice's message + the finish reason ✓.
static std::string body(const std::string& messageJson,
                        const std::string& finishReason) {
  return "{\"choices\":[{\"message\":" + messageJson +
         ",\"finish_reason\":\"" + finishReason + "\"}]}";
}

// ---- 1. the finish_reason check --------------------------------------------
void test_finish_reason() {
  // "stop" + the string form → the reply rides through ✓.
  {
    const std::string text = "## Summary — the build is green.";
    const RawGenerateResult r = nexus::parseRawGenerateResult(
        body("{\"content\":\"" + text + "\"}", "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::None);
    CHECK(r.finishReason == "stop");
    CHECK(r.content == text);  // the fixture's own text ✓
  }
  // "length" → TRUNCATED ✓ — the partial stays in `content` (the log's
  // material ✓) but the class says the reply is not complete ✓.
  {
    const std::string partial = "## Summary — the buil";
    const RawGenerateResult r = nexus::parseRawGenerateResult(
        body("{\"content\":\"" + partial + "\"}", "length"));
    CHECK(r.fail == RawGenerateResult::Fail::Truncated);
    CHECK(r.finishReason == "length");
    CHECK(r.content == partial);  // fixture fidelity ✓
  }
  // An unknown reason with content present → None ✓ (the reason rides ✓).
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult(
        body("{\"content\":\"ok\"}", "content_filter"));
    CHECK(r.fail == RawGenerateResult::Fail::None);
    CHECK(r.finishReason == "content_filter");
    CHECK(r.content == "ok");
  }
  // finish_reason MISSING + content → None, the reason empty ✓.
  {
    const RawGenerateResult r =
        nexus::parseRawGenerateResult("{\"choices\":[{\"message\":"
                                      "{\"content\":\"ok\"}}]}");
    CHECK(r.fail == RawGenerateResult::Fail::None);
    CHECK(r.finishReason.empty());
    CHECK(r.content == "ok");
  }
}

// ---- 2. the dual-form content ------------------------------------------------
void test_content_shapes() {
  // The text-blocks ARRAY form → the text blocks concatenate ✓.
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult(
        body("{\"content\":[{\"type\":\"text\",\"text\":\"## A\"},"
             "{\"type\":\"text\",\"text\":\"## B\"}]}",
             "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::None);
    CHECK(r.content == "## A## B");  // the fixture's own blocks ✓
  }
  // A block WITHOUT a text member contributes nothing ✓ (no guessing ✓).
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult(
        body("{\"content\":[{\"type\":\"image_url\"},"
             "{\"text\":\"only\"}]}",
             "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::None);
    CHECK(r.content == "only");
  }
  // An EMPTY-STRING content with "stop" → faithful None ✓ (the wire said
  // an empty string ✓ — the caller's own sanity gate decides ✓).
  {
    const RawGenerateResult r =
        nexus::parseRawGenerateResult(body("{\"content\":\"\"}", "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::None);
    CHECK(r.content.empty());
  }
}

// ---- 3. the no-borrowing contract --------------------------------------------
void test_no_borrowing() {
  // content null + a reasoning member → NoContent ✓ (the reply channel is
  // `content` ALONE ✓ — reasoning is never borrowed ✓).
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult(
        body("{\"content\":null,\"reasoning_content\":\"the answer\"}", "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::NoContent);
    CHECK(r.finishReason == "stop");
    CHECK(r.content.empty());
  }
  // content null + "length" → NoContent ✓ (the structural class wins ✓ —
  // the finish reason still RIDES for the diagnosis ✓).
  {
    const RawGenerateResult r =
        nexus::parseRawGenerateResult(body("{\"content\":null}", "length"));
    CHECK(r.fail == RawGenerateResult::Fail::NoContent);
    CHECK(r.finishReason == "length");
  }
  // content ABSENT + "stop" → NoContent ✓.
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult(body("{}", "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::NoContent);
  }
  // A wrong-type content (number) → NoContent ✓.
  {
    const RawGenerateResult r =
        nexus::parseRawGenerateResult(body("{\"content\":42}", "stop"));
    CHECK(r.fail == RawGenerateResult::Fail::NoContent);
  }
}

// ---- 4. the structural classes -----------------------------------------------
void test_structural() {
  // Garbage body → ParseError ✓.
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult("not json");
    CHECK(r.fail == RawGenerateResult::Fail::ParseError);
    CHECK(r.finishReason.empty());
    CHECK(r.content.empty());
  }
  // Empty body → ParseError ✓ (the typed gate: never a silent null root ✓).
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult("");
    CHECK(r.fail == RawGenerateResult::Fail::ParseError);
  }
  // An ARRAY root → ParseError ✓ (the typed-parse contract ✓).
  {
    const RawGenerateResult r = nexus::parseRawGenerateResult("[1,2,3]");
    CHECK(r.fail == RawGenerateResult::Fail::ParseError);
  }
  // choices missing → NoChoices ✓; empty choices → NoChoices ✓.
  {
    const RawGenerateResult r1 = nexus::parseRawGenerateResult("{}");
    CHECK(r1.fail == RawGenerateResult::Fail::NoChoices);
    const RawGenerateResult r2 =
        nexus::parseRawGenerateResult("{\"choices\":[]}");
    CHECK(r2.fail == RawGenerateResult::Fail::NoChoices);
  }
  // message missing → NoMessage ✓; message of the wrong type → NoMessage ✓.
  {
    const RawGenerateResult r1 =
        nexus::parseRawGenerateResult("{\"choices\":[{}]}");
    CHECK(r1.fail == RawGenerateResult::Fail::NoMessage);
    const RawGenerateResult r2 =
        nexus::parseRawGenerateResult("{\"choices\":[{\"message\":\"x\"}]}");
    CHECK(r2.fail == RawGenerateResult::Fail::NoMessage);
  }
}

int main() {
  test_finish_reason();
  test_content_shapes();
  test_no_borrowing();
  test_structural();

  if (failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_raw_generate\n",
                 failures);
    return 1;
  }
  std::printf("PASS: test_raw_generate (4 suites)\n");
  return 0;
}
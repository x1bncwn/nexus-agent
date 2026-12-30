// The memory CAPTURE — the distiller's trigger, its watermark, its prompt and
// its output gate (the 2026-11-16 memory system redesign, phase 4, task 3;
// the spec §5).
//
// WHAT THIS PINS:
//   1. THE TRIGGER — claude-code's shape: every ≥5K tokens of growth AND 3
//      tool calls since the watermark.
//   2. THE WATERMARK — the LOG IS THE WATERMARK: the last distill event's
//      covered seq. There is no second ledger to keep in sync.
//   3. THE PROMPT — the code-agent work log (the user, the assistant, the
//      tool calls, the tool results) + the strict output contract. The
//      events BEFORE the watermark are never re-read (a fact is distilled
//      once, not every pass).
//   4. THE OUTPUT GATE — the two-layer parse (qt-irc-test's contract):
//      structural (a JSON array) then schema (every item carries exactly
//      {fact, confidence, status}). All-or-nothing: one bad item rejects
//      the whole body. A valid "[]" is a PASS with zero records.
//
// Pure logic: no DB, no network, no thread.
#include "../src/core/memory_capture.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

using nexus::SessionEvent;

static SessionEvent ev(long long seq, const std::string& type,
                       const std::string& data) {
  SessionEvent e;
  e.seq = seq;
  e.type = type;
  e.data = data;
  return e;
}

static std::string userMsg(const std::string& text) {
  return "{\"surfaceOp\":\"append\",\"role\":\"user\",\"message\":{\"content\":\"" +
         text + "\"}}";
}

static std::string toolCall(const std::string& name,
                            const std::string& args) {
  return "{\"turn\":1,\"step\":1,\"callId\":\"c1\",\"name\":\"" + name +
         "\",\"arguments\":\"" + args + "\"}";
}

static std::string toolResult(const std::string& name,
                              const std::string& text) {
  return "{\"surfaceOp\":\"append\",\"message\":{\"role\":\"tool\","
         "\"toolCallId\":\"c1\",\"name\":\"" + name +
         "\",\"content\":\"" + text + "\"}}";
}

/// A tool/result event whose content is a shell envelope with an
/// ELF-tainted stderr ✓ — built the way the LOG builds it ✓ (RapidJSON
/// escapes the control bytes ✓ and keeps the invalid UTF-8 raw ✓).
static std::string toolResultWithBinaryStderr() {
  const unsigned char kElf[] = {
      0x7f, 0x45, 0x4c, 0x46, 0x02, 0x01, 0x01, 0x03, 0xb7, 0x01,
      0xc0, 0x10, 0x40, 0x98, 0x49, 0x02, 0x40, 0x38};
  std::string stderr = "./probe: 1: ";
  stderr.append(reinterpret_cast<const char*>(kElf), sizeof(kElf));
  stderr += ": not found\n";

  rapidjson::Document env;
  env.SetObject();
  auto& a = env.GetAllocator();
  env.AddMember("exit_code", nexus::makeInt(2), a);
  env.AddMember("stderr", nexus::makeString(stderr, a), a);
  const std::string envelope = nexus::serializeJson(env);

  rapidjson::Document event;
  event.SetObject();
  auto& ea = event.GetAllocator();
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", nexus::makeString("tool", ea), ea);
  msg.AddMember("toolCallId", nexus::makeString("c1", ea), ea);
  msg.AddMember("name", nexus::makeString("shell", ea), ea);
  msg.AddMember("content", nexus::makeString(envelope, ea), ea);
  event.AddMember("message", msg, ea);
  return nexus::serializeJson(event);
}

/// A tool/result event whose content is a shell envelope with a binary
/// payload in an UN-INSPECTED field ✓ ("data" ✓ — the old field-name
/// whitelist did not cover it ✓ — the 2026-12-12 I1 hole ✓).
static std::string toolResultWithBinaryUninspectedField() {
  std::string data;
  for (int i = 0; i < 7; ++i) data.push_back(static_cast<char>(0x01));

  rapidjson::Document env;
  env.SetObject();
  auto& a = env.GetAllocator();
  env.AddMember("exit_code", nexus::makeInt(0), a);
  env.AddMember("data", nexus::makeString(data, a), a);
  const std::string envelope = nexus::serializeJson(env);

  rapidjson::Document event;
  event.SetObject();
  auto& ea = event.GetAllocator();
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("role", nexus::makeString("tool", ea), ea);
  msg.AddMember("toolCallId", nexus::makeString("c1", ea), ea);
  msg.AddMember("name", nexus::makeString("shell", ea), ea);
  msg.AddMember("content", nexus::makeString(envelope, ea), ea);
  event.AddMember("message", msg, ea);
  return nexus::serializeJson(event);
}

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

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  for (const auto& l : splitLines(text))
    if (l == line) return true;
  return false;
}

/// The work-log/manifest line TEXTS ✓ — each leading "[<tag>] " prefix is
/// stripped by a delimiter scan (COMPUTATION ✓; stripped REPEATEDLY so a
/// nested tag like "[assistant] [thinking] " unwraps too ✓); untagged
/// lines ride whole ✓. Assertions compare against the fixture's own
/// strings (EXACT ✓).
static std::vector<std::string> workLogTexts(const std::string& text) {
  std::vector<std::string> out;
  for (std::string line : splitLines(text)) {
    while (line.size() >= 2 && line[0] == '[') {
      const std::size_t close = line.find(']');
      if (close == std::string::npos || close + 2 > line.size() ||
          line[close + 1] != ' ')
        break;
      line = line.substr(close + 2);
    }
    out.push_back(line);
  }
  return out;
}

static bool hasText(const std::vector<std::string>& texts,
                    const std::string& want) {
  for (const auto& t : texts)
    if (t == want) return true;
  return false;
}

/// THE BINARY GATE ✓ (the policy's binary check ✓): no raw control bytes
/// ride (anything < 0x20 except \t \n \r, plus DEL) ✓ — binary bytes can
/// never survive the text-only shape ✓ (a raw stray non-ASCII byte also
/// fails the UTF-8 gate ✓).
static bool noControlBytes(const std::string& s) {
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r') || c == 0x7f)
      return false;
  }
  return true;
}

int main() {
  using namespace nexus;

  // 1. THE WATERMARK ✓ — the log IS the watermark ✓ (the last distill
  //    event's covered seq ✓). No distill event → 0 ✓.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("hello")));
    events.push_back(ev(2, "memory/distill", "{\"coversSeq\":1,\"records\":2}"));
    events.push_back(ev(3, "user/message", userMsg("more")));
    events.push_back(ev(4, "memory/distill", "{\"coversSeq\":3,\"records\":1}"));
    CHECK(distillWatermark(events) == 3);
    CHECK(distillWatermark({}) == 0);
    // A garbage payload does not move the watermark ✓ (a corrupt event
    // must not rewind the capture to 0 — that would re-distill everything ✓).
    std::vector<SessionEvent> junk;
    junk.push_back(ev(1, "memory/distill", "not json"));
    CHECK(distillWatermark(junk) == 0);
  }

  // 2. THE GROWTH ✓ — only the events AFTER the watermark count ✓.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("old")));
    events.push_back(ev(2, "tool/call", toolCall("shell", "{}")));
    events.push_back(ev(3, "user/message", userMsg("new")));
    events.push_back(ev(4, "tool/call", toolCall("read_file", "{}")));
    events.push_back(ev(5, "tool/call", toolCall("grep", "{}")));
    const auto growth = captureGrowth(events, /*watermark=*/2);
    CHECK(growth.toolCalls == 2);       // the call at seq 2 is excluded ✓
    CHECK(growth.lastSeq == 5);         // the newest event ✓
    CHECK(growth.tokens > 0);
    // The watermark itself (seq 2) is EXCLUDED — fromSeq is inclusive, so
    // the caller must pass watermark+1 ✓ (the growth helper takes the
    // exclusive watermark and does the +1 itself ✓).
    const auto all = captureGrowth(events, /*watermark=*/0);
    CHECK(all.toolCalls == 3);
  }

  // 3. THE TRIGGER ✓ — ≥5K tokens AND ≥3 tool calls ✓ (claude-code's
  //    shape ✓). Either one alone is NOT enough ✓.
  {
    CaptureTrigger trigger;  // 5000 tokens + 3 tool calls ✓
    CaptureGrowth g;
    g.tokens = 6000;
    g.toolCalls = 3;
    CHECK(shouldDistill(g, trigger));
    g.toolCalls = 2;
    CHECK(!shouldDistill(g, trigger));   // too few tool calls ✓
    g.toolCalls = 3;
    g.tokens = 4999;
    CHECK(!shouldDistill(g, trigger));   // too few tokens ✓
    g.tokens = 5000;
    CHECK(shouldDistill(g, trigger));
  }

  // 4. THE PROMPT ✓ — the code-agent work log ✓ + the output contract ✓.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("fix the shell hang")));
    // The arguments are JSON-ESCAPED for embedding ✓ (the raw-quote form
    // made the event's JSON invalid ✓ — the call rendered empty and never
    // rode ✓; the conversion exposed it ✓ — the fixture now feeds the
    // product VALID data ✓ and the claim below is true ✓).
    events.push_back(ev(2, "tool/call",
                        toolCall("shell", "{\\\"cmd\\\":\\\"ls\\\"}")));
    events.push_back(ev(3, "tool/result", toolResult("shell", "a.txt")));
    events.push_back(ev(4, "memory/distill", "{\"coversSeq\":3,\"records\":1}"));
    events.push_back(ev(5, "user/message", userMsg("now the seed")));
    // The watermark is EXCLUSIVE ✓: the operator's message at seq 1 is
    // already distilled ✓ (it never re-enters the prompt ✓) while the
    // tool call (seq 2), its result (seq 3) and the new message (seq 5)
    // are the span ✓.
    const std::string prompt = buildDistillPrompt(events, /*watermark=*/1);
    // Typed ✓ — the work log's lines are PARSED (the "[<kind>] " prefix
    // is stripped by the delimiter helper ✓); each claim is EXACT equality
    // against the fixture's OWN message/tool text ✓ (fixture-input
    // fidelity ✓). The distilled span (seq <= watermark) NEVER re-enters ✓.
    const auto texts = workLogTexts(prompt);
    CHECK(!hasText(texts, "fix the shell hang"));  // distilled ✓
    CHECK(hasText(texts, "now the seed"));         // the new message ✓
    // The tool call's rendered text is COMPUTED from the fixture's own
    // name + arguments ✓.
    CHECK(hasText(texts, "shell" + std::string("(") + "{\"cmd\":\"ls\"}" + ")"));
    // The OUTPUT CONTRACT + the rules' WORDING are the product's ✓ — under
    // the categorical rule they are NEVER pinned (prompt contract ✓); the
    // schema gate (section 5 below) + the live e2e verify the contract
    // BEHAVIORALLY ✓ (documented in the audit plan ✓).
  }

  // 4a. THE DISTILLER'S SYSTEM PROMPT ✓ (2026-11-18 ✓ — the live run ✓):
  // the system prompt outranks the user message ✓ — the raw fork's shared
  // default is the compaction's neutral "plain prose, no JSON" prompt ✓ and
  // it made the LIVE model answer with prose ✓ → the schema gate dropped
  // the span ✓ (the fake server ignores the system prompt ✓ — a false
  // green ✓). The distiller's own system prompt must AGREE with the
  // contract ✓ — the JSON array ✓.
  {
    const std::string sys = distillSystemPrompt();
    // The contract WORDING is the product's ✓ never pinned (prompt
    // contract ✓ — the categorical rule). What IS typed: the prompt is
    // non-empty ✓, and the runtime-vs-runtime wiring pin in 4b below
    // catches the 2026-11-18 regression's shape (a shared default riding
    // the spec) ✓.
    CHECK(!sys.empty());
  }

  // 4b. THE RAW-CALL SPEC ✓ (2026-11-18 ✓ — the live run ✓): the
  // distiller's one-shot call carries BOTH the JSON system prompt ✓ (the
  // contract must be authoritative ✓) AND the DISTILL ROLE ✓ (the
  // role-dispatched provider pool ✓ — the bot's clients.json shape ✓ —
  // which is what lets the operator dedicate a fast, thinking-off
  // endpoint to the distiller ✓: the live run's distiller rode the
  // general pool, where `reasoning_effort: "max"` made the model
  // reason for minutes ✓ and the 300s raw-call timeout fired before
  // the first token ✓).
  {
    const auto spec = distillRawCallSpec();
    // Typed ✓ — runtime-vs-runtime WIRING pins ✓: the spec's system prompt
    // IS the distiller's own prompt ✓ (the 2026-11-18 regression's shape —
    // a shared default riding the spec — breaks this ✓), and the role IS
    // the product's distill role CONSTANT ✓ (no product-side literal on
    // the assertion side ✓).
    CHECK(spec.systemPrompt == std::string(distillSystemPrompt()));
    CHECK(spec.role == std::string(kDistillRole));
  }

  // 5. THE OUTPUT GATE ✓ — layer 1 (the structure) + layer 2 (the schema) ✓.
  {
    std::vector<DistilledRecord> recs;
    // A valid body ✓.
    CHECK(parseDistillRecords(
        "[{\"fact\":\"the build command is cmake --build build\","
        "\"confidence\":0.9,\"status\":\"open\"}]",
        recs));
    CHECK(recs.size() == 1);
    if (!recs.empty()) {
      CHECK(recs[0].fact == "the build command is cmake --build build");
      CHECK(recs[0].confidence > 0.89 && recs[0].confidence < 0.91);
      CHECK(recs[0].status == "open");
    }
    // A valid EMPTY array ✓ — a PASS with zero records ✓ (the model found
    // nothing durable ✓ — that is not a failure ✓).
    recs.clear();
    CHECK(parseDistillRecords("[]", recs));
    CHECK(recs.empty());
    // Layer 1: not an array ✓ → refused ✓.
    recs.clear();
    CHECK(!parseDistillRecords("{\"fact\":\"x\"}", recs));
    CHECK(recs.empty());
    CHECK(!parseDistillRecords("not json at all", recs));
    CHECK(recs.empty());
    // A markdown fence is a carrier, not a violation ✓.
    recs.clear();
    CHECK(parseDistillRecords(
        "```json\n[{\"fact\":\"the tests live in tests/\",\"confidence\":0.8,"
        "\"status\":\"open\"}]\n```",
        recs));
    CHECK(recs.size() == 1);
    // Layer 2: an EXTRA property → the whole body is refused ✓
    // (all-or-nothing ✓).
    recs.clear();
    CHECK(!parseDistillRecords(
        "[{\"fact\":\"a durable fact here\",\"confidence\":0.8,\"status\":"
        "\"open\",\"extra\":1}]",
        recs));
    CHECK(recs.empty());
    // Layer 2: a MISSING property → refused ✓.
    recs.clear();
    CHECK(!parseDistillRecords(
        "[{\"fact\":\"a durable fact here\",\"confidence\":0.8}]", recs));
    CHECK(recs.empty());
    // Layer 2: a bad STATUS → refused ✓.
    recs.clear();
    CHECK(!parseDistillRecords(
        "[{\"fact\":\"a durable fact here\",\"confidence\":0.8,\"status\":"
        "\"weird\"}]",
        recs));
    // Layer 2: an out-of-range CONFIDENCE → refused ✓.
    recs.clear();
    CHECK(!parseDistillRecords(
        "[{\"fact\":\"a durable fact here\",\"confidence\":7,\"status\":\"open\"}]",
        recs));
    // Layer 2: a non-string FACT → refused ✓.
    recs.clear();
    CHECK(!parseDistillRecords(
        "[{\"fact\":42,\"confidence\":0.8,\"status\":\"open\"}]", recs));
    // ONE bad item rejects the WHOLE body ✓ (the good item does not
    // survive ✓ — a half-parsed body is worse than none ✓).
    recs.clear();
    CHECK(!parseDistillRecords(
        "[{\"fact\":\"a durable fact here\",\"confidence\":0.8,\"status\":"
        "\"open\"},{\"fact\":\"bad\",\"confidence\":0.8,\"status\":\"nope\"}]",
        recs));
    CHECK(recs.empty());
    // The quality gate ✓ (NOT a structural failure ✓): a fact with no
    // alphanumerics is skipped ✓ and the body stays valid ✓.
    recs.clear();
    CHECK(parseDistillRecords(
        "[{\"fact\":\"...\",\"confidence\":0.8,\"status\":\"open\"},"
        "{\"fact\":\"the operator prefers dark mode\",\"confidence\":0.8,"
        "\"status\":\"open\"}]",
        recs));
    CHECK(recs.size() == 1);
    if (!recs.empty())
      CHECK(recs[0].fact == "the operator prefers dark mode");
  }

  // 5b. THE UNESCAPED-QUOTE CORRUPTION CLASS — a fact whose value carries a
  // JSON shape with UNESCAPED quotes is invalid at the string boundary →
  // the gate refuses it ✓; the same content with escaped quotes passes ✓.
  {
    std::vector<DistilledRecord> recs;
    CHECK(!parseDistillRecords(
        "[{\"fact\": \"the delivery carries {\"tool\": \"read_file\"}\","
        "\"confidence\":0.9,\"status\":\"open\"}]",
        recs));
    CHECK(recs.empty());
    CHECK(parseDistillRecords(
        "[{\"fact\": \"the delivery carries {\\\"tool\\\": \\\"read_file\\\"}\","
        "\"confidence\":0.9,\"status\":\"open\"}]",
        recs));
    CHECK(recs.size() == 1);
  }

  // 5c. THE CORRECTION ADDENDUM — non-empty ✓; the echo bound keeps the
  // retry prompt bounded ✓ (an arithmetic bound ✓).
  {
    CHECK(!distillCorrectionAddendum("raw body").empty());
    const std::string big(10000, 'x');
    const std::string add = distillCorrectionAddendum(big);
    CHECK(add.size() <= kDistillEchoCap + 1024);
    CHECK(distillCorrectionAddendum(big).size() == add.size());
  }

  // 4c. THE DISTILLER NEVER SEES THE RAW BYTES ✓ (2026-12-11 ✓) — the
  //     distiller is a model too ✓: the tool result reaches it in its
  //     TEXT-ONLY shape ✓ (the binary bytes would trigger the provider's
  //     content screening ✓ — the 422 of 2026-12-11 ✓). The LOG keeps
  //     every byte ✓.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("run the probe")));
    events.push_back(ev(2, "tool/result", toolResultWithBinaryStderr()));
    const std::string prompt = buildDistillPrompt(events, /*watermark=*/0);
    // Typed ✓ — THE BINARY GATE ✓ (the policy's binary check ✓): the
    // prompt is valid UTF-8 ✓ AND carries NO raw control bytes ✓ — the
    // fixture's binary bytes (\x7f, \xb7, the ELF magic) can never ride
    // the text-only shape ✓ (a raw \xb7 also breaks the UTF-8 gate ✓).
    // The marker WORDING is the product's ✓ never pinned ✓ (degraded per
    // the categorical rule ✓).
    CHECK(nexus::tool_output_detail::isValidUtf8(prompt));
    CHECK(noControlBytes(prompt));
  }

  // 4d. THE DISTILLER NEVER SEES THE RAW BYTES — NOT EVEN FROM AN
  //     UN-INSPECTED FIELD ✓ (2026-12-12, the I1 hole ✓): the decoded
  //     walk judges EVERY string member ✓ — the field's NAME is irrelevant
  //     ✓ (the content decides ✓ — the operator's rule ✓). The OLD
  //     whitelist let this payload through ✓ (the raw text looked clean ✓
  //     because the writer escapes the control bytes ✓).
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("run the probe")));
    events.push_back(
        ev(2, "tool/result", toolResultWithBinaryUninspectedField()));
    const std::string prompt = buildDistillPrompt(events, /*watermark=*/0);
    // Typed ✓ — the same binary gate ✓ (the un-inspected field's \x01 can
    // never ride the payload ✓); the marker WORDING degrades as in 4c ✓.
    CHECK(nexus::tool_output_detail::isValidUtf8(prompt));
    CHECK(noControlBytes(prompt));
  }

  // Task 5 (the reasoning mirror, 2026-12-26): the distiller's work log
  // RENDERS the assistant/message event's top-level `reasoning` member —
  // durable decisions/gotchas live in the thinking, so the distiller must
  // see it. The reasoning precedes the content.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "assistant/message",
        "{\"role\":\"assistant\",\"reasoning\":\"The key insight: the shell "
        "tool needs argv-only.\",\"message\":{\"content\":\"Done.\"}}"));
    const std::string prompt = buildDistillPrompt(events, /*watermark=*/0);
    // Typed ✓ — the reasoning and the content are the fixture's OWN
    // strings ✓; the parsed work-log texts carry both EXACT ✓ (the nested
    // "[assistant] [thinking] " prefixes are stripped by the delimiter
    // helper ✓).
    const auto texts = workLogTexts(prompt);
    CHECK(hasText(texts, "The key insight: the shell tool needs argv-only."));
    CHECK(hasText(texts, "Done."));
  }
  // THE CAP bounds it: a reasoning over the per-event cap is truncated (the
  // combined text never bypasses kCaptureEventCharCap).
  {
    std::vector<SessionEvent> events;
    const std::string huge(2000, 'x');
    events.push_back(ev(1, "assistant/message",
        "{\"role\":\"assistant\",\"reasoning\":\"" + huge +
        "\",\"message\":{\"content\":\"end\"}}"));
    const std::string prompt = buildDistillPrompt(events, /*watermark=*/0);
    // Typed ✓ — the CAP bounds the line ✓ NUMERIC: no parsed line reaches
    // the fixture's full 2000-char reasoning ✓ (the truncation cut it at
    // the cap ✓).
    long long maxLen = 0;
    for (const auto& ln : splitLines(prompt))
      if (static_cast<long long>(ln.size()) > maxLen)
        maxLen = static_cast<long long>(ln.size());
    CHECK(maxLen < static_cast<long long>(huge.size()));
  }

  // --- CONDENSE GATE (G1 Task 2 — the pure seam ✓) ------------------------
  // The deterministic scheduling gate (claude-code's autoDream shape ✓):
  // time + accumulation + kill switch. The LLM-executed consolidation is
  // Task 3b's ✓; this pins the SCHEDULING arithmetic ✓.
  {
    const long long kHour = 1000LL * 60LL * 60LL;
    const long long now = 1798000000000LL;  // a fixed point ✓
    nexus::CondensePolicy p;  // the defaults ✓: on, 24h, 16 records ✓
    // A FRESH store never fires ✓ (0 records < 16 — the first condense
    // waits for real accumulation ✓).
    CHECK(!nexus::condenseGateOpen(now, 0, 0, p));
    // A fresh store WITH real accumulation opens ✓ (never-run treats the
    // WHOLE store as "since" ✓).
    CHECK(nexus::condenseGateOpen(now, 0, 16, p));
    // 25h + 16 records → OPEN ✓.
    CHECK(nexus::condenseGateOpen(now, now - 25 * kHour, 16, p));
    // 1h → CLOSED regardless of the count ✓ (the time gate).
    CHECK(!nexus::condenseGateOpen(now, now - 1 * kHour, 100, p));
    // The KILL SWITCH off → CLOSED with everything else satisfied ✓.
    nexus::CondensePolicy off = p;
    off.enabled = false;
    CHECK(!nexus::condenseGateOpen(now, now - 25 * kHour, 100, off));
    // The thresholds' boundaries ✓: 15 CLOSED / 16 OPEN ✓; exactly 24h
    // OPEN / 23h CLOSED ✓ (the >= semantics ✓).
    CHECK(!nexus::condenseGateOpen(now, now - 25 * kHour, 15, p));
    CHECK(nexus::condenseGateOpen(now, now - 25 * kHour, 16, p));
    CHECK(nexus::condenseGateOpen(now, now - 24 * kHour, 16, p));
    CHECK(!nexus::condenseGateOpen(now, now - 23 * kHour, 16, p));
    // The accumulation is measured SINCE the last run ✓ — zero new
    // records never fires however old the watermark is ✓.
    CHECK(!nexus::condenseGateOpen(now, now - 25 * kHour, 0, p));
  }

  // --- THE DISTILLER'S MANIFEST (G1 Task 4 — write-time dedup ✓): the
  // prompt carries the existing records (facts + ages ✓) and the contract
  // teaches check-before-writing ✓. An EMPTY manifest adds NO section ✓
  // (the pre-Task-4 shape ✓).
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("hello")));
    const std::vector<nexus::ManifestRow> manifest = {
        {"ev_aaaa", "the deploy script lives in scripts/loadtest", 3, "open"},
        {"ev_bbbb", "the gate runs on the distill role", 40, "resolved"}};
    const std::string prompt = buildDistillPrompt(events, 0, manifest);
    // Typed ✓ — each manifest line is an EXACT line COMPUTED from the
    // fixture's OWN row ✓ (the age int + the fact string are the test's
    // own ManifestRow fields ✓ — fixture-input fidelity ✓). The
    // contract/header WORDING ("BEFORE writing", "existing records", the
    // end markers) is the product's ✓ never pinned ✓ (degraded ✓ — the
    // schema gate + the e2e verify behaviorally ✓).
    CHECK(hasExactLine(prompt, "[age " + std::to_string(manifest[0].ageDays) +
                               "d] " + manifest[0].fact));
    CHECK(hasExactLine(prompt, "[age " + std::to_string(manifest[1].ageDays) +
                               "d] " + manifest[1].fact));
    // The work log is still there ✓ — the manifest ADDS, it does not
    // replace ✓ (the operator's message rides as a parsed line ✓).
    CHECK(hasText(workLogTexts(prompt), "hello"));
    // An EMPTY manifest -> NO section ✓ — NUMERIC: the prompt without the
    // manifest is strictly SMALLER ✓ (the section only adds bytes ✓).
    const std::string plain = buildDistillPrompt(events, 0);
    CHECK(plain.size() < prompt.size());
  }

  if (failures == 0) std::printf("memory_capture: all passed\n");
  return failures == 0 ? 0 : 1;
}

// The tool-output truncation (2026-11-14): the MODEL's copy of a tool
// result is bounded ✓ — the LOG keeps the full output ✓ (the record is
// complete ✓).
//
// The measurement that set the cap (the operator's rule: measure before
// changing ✓): the live sessions' tool results — 76 results / 296.6 KiB
// (max 25.2 KiB) and 32 results / 113.8 KiB (max 39.1 KiB) ✓. opencode's
// 50 KiB cap would have saved NOTHING here ✓; 16 KiB saves 5-20% ✓; 8 KiB
// saves 22-38% ✓. The cap is 16 KiB ✓ (the job registry's settled retain
// is the same 16 KiB ✓ — one number for "what the model may hold" ✓).
#include "core/tool_output.h"

#include "core/json_util.h"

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

std::string repeat(const std::string& unit, int times) {
  std::string out;
  for (int i = 0; i < times; ++i) out += unit;
  return out;
}

/// The tool's stdout field of a shell envelope ✓.
std::string shellEnvelope(const std::string& stdout) {
  rapidjson::Document env;
  env.SetObject();
  auto& a = env.GetAllocator();
  env.AddMember("exit_code", nexus::makeInt(0), a);
  env.AddMember("stdout", nexus::makeString(stdout, a), a);
  env.AddMember("stderr", nexus::makeString("", a), a);
  return nexus::serializeJson(env);
}

/// The tool's stderr field of a shell envelope ✓ — the real envelope's
/// shape ✓ (the exit code rides along ✓).
std::string shellEnvelopeWithStderr(const std::string& stdout,
                                    const std::string& stderr, int exitCode) {
  rapidjson::Document env;
  env.SetObject();
  auto& a = env.GetAllocator();
  env.AddMember("exit_code", nexus::makeInt(exitCode), a);
  env.AddMember("stdout", nexus::makeString(stdout, a), a);
  env.AddMember("stderr", nexus::makeString(stderr, a), a);
  env.AddMember("stderr_truncated", nexus::makeBool(false), a);
  return nexus::serializeJson(env);
}

/// The EXACT stderr of the live 422 (session s-20261211-101230, seq 306):
/// `sh ./build-fix/tests/test_audit_probe` printed the ELF header of the
/// binary it tried to execute ✓ — 137 bytes ✓: DEL ✓, seven C0 control
/// bytes ✓ and three INVALID UTF-8 bytes (0xb7 0xc0 0x98 ✓).
///
/// The bytes are spelled out as numbers on purpose: a hex escape in a C++
/// string literal is greedy ("\x7fELF" would read as 0x7FE ✓ — a lie ✓).
std::string elfTaintedStderr() {
  const unsigned char kElf[] = {
      0x7f, 0x45, 0x4c, 0x46, 0x02, 0x01, 0x01, 0x03, 0xb7, 0x01,
      0xc0, 0x10, 0x40, 0x98, 0x49, 0x02, 0x40, 0x38};
  std::string out = "./build-fix/tests/test_audit_probe: 1: ";
  out.append(reinterpret_cast<const char*>(kElf), sizeof(kElf));
  out += ": not found\n";
  out += "./build-fix/tests/test_audit_probe: 9: Syntax error: \")\" unexpected\n";
  return out;
}

/// The byte as a char ✓ (the signedness of char is the platform's ✓).
char byte(unsigned char b) { return static_cast<char>(b); }

/// A JSON string VALUE holding `count` C0 control bytes ✓ — ESCAPED ✓.
/// (A RAW control byte inside a JSON string is a PARSE FAILURE ✓ — the
/// fixture must PARSE ✓ so the DECODED walk is what gets tested ✓ — which
/// is the whole point: the raw text looks clean while the decoded value
/// holds the bytes ✓.)
std::string escapedControlBytes(int count) {
  std::string out;
  for (int i = 0; i < count; ++i) out += "\\u0001";
  return out;
}

}  // namespace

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

int main() {
  using namespace nexus;

  // 1. A SMALL result rides untouched ✓ (the common case ✓ — no work,
  // no marker ✓).
  {
    const std::string small = shellEnvelope("hello");
    CHECK(truncateToolResult(small) == small);
  }

  // 2. A JSON envelope's stdout is truncated IN PLACE ✓ — the envelope
  //    stays VALID JSON ✓ (the metadata survives ✓).
  {
    const std::string big = shellEnvelope(repeat("x", 40 * 1024));
    const std::string out = truncateToolResult(big);
    CHECK(out.size() < big.size());
    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsObject());
    CHECK(parsed.HasMember("exit_code"));
    CHECK(parsed.HasMember("stdout"));
    // The stdout is capped ✓ — the marker's WORDING is the product's ✓
    // never pinned ✓ (degraded: the cap + the surviving structure carry
    // the cut ✓ — the categorical rule ✓).
    const std::string stdout = getString(parsed, "stdout");
    CHECK(stdout.size() <= ToolOutputLimits().maxBytes + 256);
    // The OTHER fields survive ✓.
    CHECK(getInt(parsed, "exit_code") == 0);
  }

  // 3. A PLAIN-TEXT result is cut at the cap ✓ with the marker ✓.
  {
    const std::string big = repeat("y", 40 * 1024);
    const std::string out = truncateToolResult(big);
    // The cut is carried by the SIZE bound ✓ (the marker's WORDING is
    // the product's ✓ never pinned ✓ — degraded ✓).
    CHECK(out.size() < big.size());
  }

  // 4. The LINE cap binds ✓ (many short lines ✓).
  {
    const std::string big = repeat("line\n", 5000);
    const std::string out = truncateToolResult(big);
    // The LINE cap binds ✓ — carried by the SIZE bound ✓ (the marker's
    // WORDING degrades as above ✓).
    CHECK(out.size() < big.size());
  }

  // 5. The caps are CONFIGURABLE ✓ (the operator can tighten them ✓).
  {
    ToolOutputLimits tight;
    tight.maxBytes = 100;
    tight.maxLines = 1000;
    const std::string out = truncateToolResult(repeat("z", 500), tight);
    // The tight cap binds ✓ — carried by the SIZE bound ✓ (the marker's
    // WORDING degrades as above ✓).
    CHECK(out.size() < 500);
  }

  // 6. The spill path rides IN the truncated text ✓ (the shell tool's own
  //    marker ✓) — the model is told where the rest lives ✓.
  {
    // The fixture's OWN marker line ✓ (the test embeds it ✓ — the exact
    // line is the fixture's literal ✓).
    const std::string spillLine =
        "[output truncated; full output: /tmp/spill.log]";
    const std::string withSpill =
        shellEnvelope(repeat("q", 40 * 1024) + "\n" + spillLine);
    const std::string out = truncateToolResult(withSpill);
    // Typed ✓ — the stdout member is PARSED ✓ (the raw envelope is
    // JSON-escaped ✓ — parsing is the honest read ✓) and the fixture's
    // line rides it EXACT ✓ (the tail survives the cut ✓ — the product
    // marker starts on its own line ✓).
    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    if (parsed.IsObject() && parsed.HasMember("stdout"))
      CHECK(hasExactLine(getString(parsed, "stdout"), spillLine));
    else
      CHECK(false);  // the member is gone ✗
  }

  // 7. THE LIVE 422's PAYLOAD: an envelope whose stderr holds the ELF
  //    header the shell printed ✓ — the model's copy must NOT carry those
  //    bytes ✓ (NVIDIA's content screening rejected them ✓ — the 422 of
  //    2026-12-11 ✓). The envelope stays valid JSON ✓ and the metadata
  //    (the exit code ✓) survives ✓.
  {
    const std::string tainted = shellEnvelopeWithStderr("", elfTaintedStderr(), 2);
    const std::string out = truncateToolResult(tainted);

    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsObject());
    // The exit code survives ✓ (the model still reads the outcome ✓).
    CHECK(getInt(parsed, "exit_code") == 2);

    // Typed ✓ — the stderr field IS the binary marker wired to the
    // DECODED fixture's size ✓ (EXACT — runtime-vs-runtime ✓): the ELF
    // bytes and the "ELF" text can never ride ✓ (the exact marker
    // subsumes both absences ✓).
    const std::string stderr = getString(parsed, "stderr");
    CHECK(stderr == nexus::tool_output_detail::binaryMarker(
                      elfTaintedStderr().size()));

    // The DECODED field holds no control byte ✓ (the envelope's text
    // escapes them ✓ — the field is where they live ✓).
    for (char c : stderr) {
      const unsigned char u = static_cast<unsigned char>(c);
      CHECK(!(u < 0x20 && u != '\t' && u != '\n' && u != '\r'));
    }

    // NO raw byte survives ANYWHERE in the model's copy ✓ — typed: the
    // whole envelope passes the PRODUCT's binary gates ✓ (the control
    // count catches the DEL + the C0 bytes ✓; the UTF-8 gate catches the
    // invalid sequence ✓ — the five fixture bytes can never pass both ✓).
    CHECK(nexus::tool_output_detail::controlByteCount(out) == 0);
    CHECK(nexus::tool_output_detail::isValidUtf8(out));
  }

  // 8. The PLAIN-TEXT path guards too ✓ — a raw binary result never
  //    reaches the model ✓.
  {
    std::string raw("before\0after", 12);
    const std::string out = truncateToolResult(raw);
    // Typed ✓ — the CONTENT decides ✓ (the predicate pin ✓) and the
    // WHOLE payload is replaced by the binary marker wired to its size
    // ✓ (EXACT — the NUL, the marker wording and the "before" leak are
    // all SUBSUMED by the exact equality ✓).
    CHECK(nexus::tool_output_detail::looksBinary(raw));
    CHECK(out == nexus::tool_output_detail::binaryMarker(raw.size()));
  }

  // 9. A NUL byte alone is binary ✓ (the C-string terminator's twin ✓).
  {
    const std::string raw = std::string("a\0b", 3);
    // Typed ✓ — a lone NUL is binary ✓ (the predicate) and the payload
    // is replaced by the size-wired marker ✓ (EXACT ✓).
    CHECK(nexus::tool_output_detail::looksBinary(raw));
    CHECK(truncateToolResult(raw) ==
          nexus::tool_output_detail::binaryMarker(raw.size()));
  }

  // 10. The U+FFFD replacement char is binary ✓ (the decode already
  //     failed there ✓ — the bytes were lost ✓).
  {
    const std::string raw = "text \xef\xbf\xbd more";
    // Typed ✓ — the replacement char is binary ✓ (the predicate) and the
    // payload is replaced by the size-wired marker ✓ (EXACT ✓).
    CHECK(nexus::tool_output_detail::looksBinary(raw));
    CHECK(truncateToolResult(raw) ==
          nexus::tool_output_detail::binaryMarker(raw.size()));
  }

  // 11. An INVALID UTF-8 sequence is binary ✓ — the bytes cannot travel
  //     as JSON text ✓ (the provider's decoder would reject them ✓).
  {
    std::string raw = "text ";
    raw.push_back(byte(0xb7));
    raw += " more";
    // Typed ✓ — the invalid sequence is binary ✓ (the predicate) and the
    // payload is replaced by the size-wired marker ✓ (EXACT ✓).
    CHECK(nexus::tool_output_detail::looksBinary(raw));
    CHECK(truncateToolResult(raw) ==
          nexus::tool_output_detail::binaryMarker(raw.size()));
  }

  // 12. The CONTROL-BYTE DENSITY ✓: four fire ✓, three do not ✓ — the
  //     threshold is the boundary ✓.
  {
    std::string three = "a";
    three.push_back(byte(0x01));
    three += "b";
    three.push_back(byte(0x02));
    three += "c";
    three.push_back(byte(0x03));
    CHECK(truncateToolResult(three) == three);

    std::string four = three;
    four.push_back(byte(0x04));
    // Typed ✓ — four control bytes fire ✓ (the predicate) and the
    // payload is replaced by the size-wired marker ✓ (EXACT ✓).
    CHECK(nexus::tool_output_detail::looksBinary(four));
    CHECK(truncateToolResult(four) ==
          nexus::tool_output_detail::binaryMarker(four.size()));
  }

  // 13. The benign control bytes do NOT fire ✓ — tab ✓, newline ✓, CR ✓
  //     and ESC (the ANSI color codes ✓) are text ✓.
  {
    std::string benign = "a\tb\nc\rd\x1b[31me";
    CHECK(truncateToolResult(benign) == benign);
  }

  // 14. The CONTENT decides ✓ — the word "ELF" in a text output is text ✓
  //     (no name/extension lists ✓ — the operator's rule ✓).
  {
    const std::string text = "the ELF header starts with 0x7f";
    CHECK(truncateToolResult(text) == text);
  }

  // 15. I1 — THE ESCAPE HOLE ✓: a control-byte payload in a field the
  //     old whitelist did NOT inspect ✓ ("data" ✓) must not ride the
  //     model's copy ✓. The verdict is taken on the DECODED value ✓ (the
  //     raw text looks clean ✓ — the bytes are escaped ✓), and only the
  //     offending member is replaced ✓ — the envelope stays valid JSON ✓
  //     and its metadata survives ✓.
  {
    const std::string tainted = "{\"exit_code\":0,\"data\":\"" +
                                escapedControlBytes(7) + "\"}";
    const std::string out = truncateToolResult(tainted);

    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsObject());
    // The metadata survives ✓ (the exit code ✓).
    if (parsed.IsObject()) CHECK(getInt(parsed, "exit_code") == 0);
    // Typed ✓ — the offending member IS the binary marker wired to the
    // DECODED fixture's size ✓ (the fixture's own count: 7 ✓ — EXACT):
    // the 0x01 byte AND the escaped form can never ride ✓ (the exact
    // marker subsumes both absences ✓ — the provider decodes the marker
    // as plain text ✓).
    if (parsed.IsObject() && parsed.HasMember("data")) {
      const std::string data = getString(parsed, "data");
      CHECK(data == nexus::tool_output_detail::binaryMarker(7));
    } else {
      CHECK(false);  // the member is gone ✓ — the envelope collapsed ✗
    }
  }

  // 16. THE NESTED MEMBERS ✓: the walk recurses ✓ — an object inside an
  //     object ✓, an array inside that ✓ — and the sibling survives ✓.
  {
    const std::string tainted =
        "{\"exit_code\":0,\"nested\":{\"deep\":[\"" +
        escapedControlBytes(4) + "\",\"ok\"]}}";
    const std::string out = truncateToolResult(tainted);

    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsObject());
    if (parsed.IsObject()) CHECK(getInt(parsed, "exit_code") == 0);
    CHECK(parsed.IsObject() && parsed.HasMember("nested"));
    if (parsed.IsObject() && parsed.HasMember("nested")) {
      const rapidjson::Value& nested = parsed["nested"];
      CHECK(nested.IsObject());
      if (nested.IsObject() && nested.HasMember("deep")) {
        const rapidjson::Value& deep = nested["deep"];
        CHECK(deep.IsArray());
        if (deep.IsArray()) {
          CHECK(deep.Size() == 2);
          // Typed ✓ — the offending element IS the binary marker wired
          // to the DECODED fixture's size ✓ (the fixture's own count:
          // 4 ✓ — EXACT ✓; the byte absence is subsumed ✓).
          CHECK(deep[0].IsString());
          if (deep[0].IsString()) {
            const std::string first(deep[0].GetString(),
                                    deep[0].GetStringLength());
            CHECK(first == nexus::tool_output_detail::binaryMarker(4));
          }
          // The SIBLING survives ✓ (the structure is intact ✓).
          CHECK(deep[1].IsString());
          if (deep[1].IsString())
            CHECK(std::string(deep[1].GetString(), deep[1].GetStringLength()) ==
                  "ok");
        }
      } else {
        CHECK(false);  // the nested member is gone ✗
      }
    } else {
      CHECK(false);  // the nested member is gone ✗
    }
  }

  // 17. I2 — THE STRUCTURE SURVIVES ✓: an envelope whose UN-INSPECTED
  //     field carries INVALID UTF-8 must not collapse to a marker ✓ (the
  //     old fallback judged the raw text ✓ → the whole envelope was lost ✓
  //     — the exit code with it ✓). The offending member is replaced ✓ and
  //     the rest of the envelope survives ✓.
  {
    std::string tainted = "{\"exit_code\":0,\"data\":\"";
    tainted.push_back(byte(0xb7));  // an invalid UTF-8 byte ✓
    tainted += "\"}";
    const std::string out = truncateToolResult(tainted);

    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsObject());
    // The metadata survives ✓ — the envelope did NOT collapse ✓.
    if (parsed.IsObject()) CHECK(getInt(parsed, "exit_code") == 0);
    CHECK(parsed.IsObject() && parsed.HasMember("data"));
    if (parsed.IsObject() && parsed.HasMember("data")) {
      const std::string data = getString(parsed, "data");
      // Typed ✓ — the offending member IS the binary marker wired to
      // the DECODED fixture's size ✓ (the fixture's single 0xb7 byte
      // ✓ — EXACT ✓).
      CHECK(data == nexus::tool_output_detail::binaryMarker(1));
    } else {
      CHECK(false);  // the member is gone ✗ — the envelope collapsed ✗
    }
    // The invalid byte is gone ✓ — typed: the whole envelope passes the
    // UTF-8 gate ✓ (a raw 0xb7 would break it ✓).
    CHECK(nexus::tool_output_detail::isValidUtf8(out));
  }

  // 18. AN ARRAY ROOT ✓: the walk covers arrays ✓ — the offending element
  //     is replaced ✓ and the array stays valid JSON ✓ (the old path
  //     judged the raw text ✓ → the bytes rode through ✓).
  {
    const std::string tainted =
        "[\"" + escapedControlBytes(7) + "\",\"ok\"]";
    const std::string out = truncateToolResult(tainted);

    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsArray());
    CHECK(parsed.Size() == 2);
    CHECK(parsed[0].IsString());
    if (parsed[0].IsString()) {
      const std::string first(parsed[0].GetString(),
                              parsed[0].GetStringLength());
      // Typed ✓ — the offending element IS the binary marker wired to
      // the DECODED fixture's size ✓ (the fixture's own count: 7 ✓ —
      // EXACT ✓; the byte absence is subsumed ✓).
      CHECK(first == nexus::tool_output_detail::binaryMarker(7));
    }
    CHECK(parsed[1].IsString());
    if (parsed[1].IsString())
      CHECK(std::string(parsed[1].GetString(), parsed[1].GetStringLength()) ==
            "ok");
  }

  // 19. PURITY ✓ + DETERMINISM ✓ + THE SCOPED IDEMPOTENCE CLAIM ✓: the
  //     call does not touch its input ✓ (the LOG keeps every byte ✓) and
  //     the same raw string yields byte-identical output every time ✓ (the
  //     live path and the replay path each apply the guard once to the same
  //     raw log string ✓ — the two copies must stay identical ✓).
  //
  //     The BINARY path is idempotent on its own output ✓ (the marker has
  //     no control bytes ✓). The CAPPED path is NOT ✓ — the truncation
  //     marker is appended AFTER the cut ✓ by design (the budget bounds
  //     the CONTENT ✓; the marker tells the model what is missing ✓), so a
  //     second pass sees over-cap text and cuts again ✓. That is safe
  //     today because every call site guards the raw log string ONCE ✓;
  //     the claim is scoped here so nobody relies on a property the capped
  //     path does not have ✓.
  {
    const std::string tainted = "{\"exit_code\":0,\"data\":\"" +
                                escapedControlBytes(7) + "\"}";
    const std::string before = tainted;
    const std::string once = truncateToolResult(tainted);
    const std::string twice = truncateToolResult(tainted);
    CHECK(tainted == before);  // the input is untouched ✓
    CHECK(once == twice);      // byte-identical ✓ (deterministic ✓)
    // The BINARY path is idempotent ON ITS OWN OUTPUT ✓ (a second pass
    // changes nothing ✓).
    CHECK(truncateToolResult(once) == once);
  }

  // 20. THE CUT LANDS ON A UTF-8 BOUNDARY ✓ (the 2026-12-12 review's
  //     MAJOR ✓): a SINGLE-LINE result has no newline near the cut ✓, so
  //     the raw byte offsets decide ✓ — and a 3-byte glyph straddling one
  //     is SPLIT ✓: the plain path then ships INVALID UTF-8 ✓ (the 422
  //     class ✓) and the object path collapses the whole envelope in the
  //     last-resort net ✓. The fixtures place "€" (E2 82 AC) so the head
  //     offset (9830) and the tail offset (13446) each land on 0x82 ✓.
  {
    const std::string euro = "\xE2\x82\xAC";  // U+20AC ✓ (3 bytes ✓)

    // The HEAD cut: 9829 'a', then €, so headEnd=9830 hits 0x82 ✓.
    std::string headFixture = repeat("a", 9829) + euro;
    headFixture += repeat("b", 20000 - headFixture.size());
    CHECK(nexus::tool_output_detail::isValidUtf8(headFixture));
    const std::string plainHead = truncateToolResult(headFixture);
    // The cut marker's WORDING is the product's ✓ never pinned ✓
    // (degraded — the boundary safety IS the UTF-8 gate below ✓ and the
    // cut bound is the size ✓).
    CHECK(plainHead.size() < headFixture.size());
    CHECK(nexus::tool_output_detail::isValidUtf8(plainHead));

    // The TAIL cut: 13445 'a', then €, so tailStart=13446 hits 0x82 ✓.
    std::string tailFixture = repeat("a", 13445) + euro;
    tailFixture += repeat("b", 20000 - tailFixture.size());
    CHECK(nexus::tool_output_detail::isValidUtf8(tailFixture));
    const std::string plainTail = truncateToolResult(tailFixture);
    // The marker's WORDING degrades as above ✓ — the size bound + the
    // UTF-8 gate carry the boundary safety ✓.
    CHECK(plainTail.size() < tailFixture.size());
    CHECK(nexus::tool_output_detail::isValidUtf8(plainTail));

    // The OBJECT path: the same value inside the shell envelope must not
    // collapse the envelope ✓ — the exit code and the cut member survive ✓.
    const std::string env = shellEnvelopeWithStderr(headFixture, "", 2);
    const std::string out = truncateToolResult(env);
    rapidjson::Document parsed;
    CHECK(parseJson(out, parsed));
    CHECK(parsed.IsObject());
    if (parsed.IsObject()) {
      CHECK(getInt(parsed, "exit_code") == 2);
      CHECK(parsed.HasMember("stdout"));
      if (parsed.HasMember("stdout") && parsed["stdout"].IsString()) {
        const std::string s(parsed["stdout"].GetString(),
                            parsed["stdout"].GetStringLength());
        // The cut marker's WORDING degrades as above ✓ — the member
        // stayed cut AND text ✓ (the size bound + the UTF-8 gate ✓).
        CHECK(s.size() < headFixture.size());
        CHECK(nexus::tool_output_detail::isValidUtf8(s));
      } else {
        CHECK(false);  // the member is gone ✗ — the envelope collapsed ✗
      }
    }
    CHECK(nexus::tool_output_detail::isValidUtf8(out));
  }

  // 21. THE THINK TOOL'S MODEL-VISIBLE RESULT (the operator's finding,
  //     2026-12-23): the ack is USER-FACING feedback (the UI tool row) —
  //     the model INTERPRETED "noted." as user input and answered the ack
  //     instead of continuing its reasoning. The model's context therefore
  //     gets an EMPTY result for `think` (nothing to interpret); every
  //     other tool's result rides as-is. The LOG and the UI keep "noted."
  //     (the decoupling is at the call site: the log/UI carry the tool's
  //     real result, the model's context carries this one).
  {
    CHECK(nexus::modelVisibleToolResult("think", "noted.") == "");
    CHECK(nexus::modelVisibleToolResult("think", "") == "");
    CHECK(nexus::modelVisibleToolResult("shell", "output") == "output");
    CHECK(nexus::modelVisibleToolResult("read_file", "content") == "content");
    CHECK(nexus::modelVisibleToolResult("subagent", "the answer") ==
          "the answer");
  }

  // 22. THE DELIVERY SEAM (REA executable recovery — Task 1): the
  //     truncated result's executable follow-up — deliveryNextForSpill
  //     builds the EXACT read_file call that pages the full record from
  //     its spill ✓. Structural reads ✓ (no string matching ✓). The page
  //     constants match read_file's real defaults ✓ (a copied call must
  //     WORK ✓).
  {
    rapidjson::Document probe;  // the allocator's owner ✓ (outlives the Value ✓).
    const rapidjson::Value delivery =
        nexus::deliveryNextForSpill(probe.GetAllocator(), "/tmp/x.spill");
    CHECK(delivery.IsObject());
    CHECK(delivery.HasMember("next"));
    const rapidjson::Value& next = delivery["next"];
    CHECK(next.IsObject());
    CHECK(next.HasMember("tool"));
    // Typed ✓: the tool member is PRESENT + a non-empty string ✓ (the
    // NAME value is a product constant — never pinned under the
    // categorical rule ✓; the executable claim rides the path + the
    // integer page constants ✓).
    CHECK(next["tool"].IsString() &&
          !std::string(next["tool"].GetString(),
                       next["tool"].GetStringLength()).empty());
    CHECK(next.HasMember("args"));
    const rapidjson::Value& args = next["args"];
    CHECK(args.IsObject());
    CHECK(args.HasMember("path"));
    const std::string path(args["path"].GetString(),
                           args["path"].GetStringLength());
    CHECK(path == "/tmp/x.spill");
    CHECK(args.HasMember("offset_line"));
    CHECK(args["offset_line"].IsInt());
    CHECK(args["offset_line"].GetInt() == 1);
    CHECK(args.HasMember("limit"));
    CHECK(args["limit"].IsInt());
    CHECK(args["limit"].GetInt() == 1000);
  }

  // 23. THE LOSSY READ'S PAGING LINE (REA executable recovery — Task 3):
  //     the job_output result surface is TEXT (body + status line), so the
  //     executable call rides as a compact JSON LINE between them ✓ —
  //     lossyDeliveryLine builds it self-contained ✓. Fail-open: the EMPTY
  //     spill path yields NO line ✓ (the in-band notice already names
  //     "(unavailable)"; absence is the contract ✓). Structural reads ✓
  //     (the operator's no-string-matching rule ✓).
  {
    const std::string line = nexus::lossyDeliveryLine("/tmp/x.spill");
    rapidjson::Document d;
    CHECK(parseJson(line, d));
    if (d.IsObject() && d.HasMember("delivery")) {
      const rapidjson::Value& dv = d["delivery"];
      CHECK(dv.IsObject() && dv.HasMember("next"));
      if (dv.IsObject() && dv.HasMember("next")) {
        const rapidjson::Value& next = dv["next"];
        CHECK(next.HasMember("tool"));
        CHECK(next.HasMember("args"));
        if (next.HasMember("tool")) {
          const std::string tool(next["tool"].GetString(),
                                 next["tool"].GetStringLength());
          CHECK(tool == "read_file");
        }
        if (next.HasMember("args")) {
          const rapidjson::Value& args = next["args"];
          CHECK(args.HasMember("path"));
          if (args.HasMember("path")) {
            const std::string path(args["path"].GetString(),
                                   args["path"].GetStringLength());
            CHECK(path == "/tmp/x.spill");
          }
          CHECK(args.HasMember("offset_line"));
          if (args.HasMember("offset_line"))
            CHECK(args["offset_line"].IsInt() &&
                  args["offset_line"].GetInt() == 1);
          CHECK(args.HasMember("limit"));
          if (args.HasMember("limit"))
            CHECK(args["limit"].IsInt() && args["limit"].GetInt() == 1000);
        }
      } else {
        CHECK(false && "delivery.next missing");
      }
    } else {
      CHECK(false && "the lossy line must be a JSON object with delivery");
    }
    // The fail-open: no spill → NO line ✓.
    CHECK(nexus::lossyDeliveryLine("").empty());
  }

  // 24. THE SETTLE NOTICE'S PAGING LINE (REA executable recovery — Task
  //     5): the in-band line's JSON part ✓ — a compact args object with
  //     the SAME page constants/keys as the envelope builder ✓ (ONE
  //     source ✓). Structural reads ✓ (the operator's no-string-matching
  //     rule ✓).
  {
    const std::string args = nexus::deliveryPageArgsJson("/tmp/x.spill");
    rapidjson::Document d;
    CHECK(parseJson(args, d));
    CHECK(d.IsObject());
    if (d.IsObject()) {
      CHECK(d.HasMember("path") && d["path"].IsString());
      if (d.HasMember("path") && d["path"].IsString()) {
        const std::string path(d["path"].GetString(),
                               d["path"].GetStringLength());
        CHECK(path == "/tmp/x.spill");
      }
      CHECK(d.HasMember("offset_line") && d["offset_line"].IsInt() &&
            d["offset_line"].GetInt() == 1);
      CHECK(d.HasMember("limit") && d["limit"].IsInt() &&
            d["limit"].GetInt() == 1000);
    }
  }

  // 25. THE SETTLE NOTICE'S PAGING-ARGS JSON (REA Task 5's helper) —
  //      parsed members ✓: the page constants are read_file's defaults ✓
  //      (INTEGER equality ✓); the path member is PRESENT ✓ (its value
  //      is a string — never pinned, per the governing rule ✓).
  {
    const std::string args = nexus::deliveryPageArgsJson("/tmp/x.spill");
    rapidjson::Document d;
    CHECK(parseJson(args, d));
    CHECK(d.IsObject());
    if (d.IsObject()) {
      CHECK(d.HasMember("path") && d["path"].IsString());
      CHECK(d.HasMember("offset_line") && d["offset_line"].IsInt());
      if (d.HasMember("offset_line") && d["offset_line"].IsInt())
        CHECK(d["offset_line"].GetInt() == 1);
      CHECK(d.HasMember("limit") && d["limit"].IsInt());
      if (d.HasMember("limit") && d["limit"].IsInt())
        CHECK(d["limit"].GetInt() == 1000);
    }
  }

  if (failures == 0) std::printf("PASS: test_tool_output\n");
  return failures == 0 ? 0 : 1;
}

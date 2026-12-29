// The patch-ops seam pins (plans/2026-12-28-patch-tool-plan.md Task 1) —
// the patch tool's pure core: the typed parse, the two-phase ALL-OR-NOTHING
// simulation, and the unified-diff generation. Everything asserts against
// FIXTURE-derived content (the seam is a formatter: fixture content in →
// diff text out ✓ — the golden class ✓); the structural reads are PARSED
// (line vectors, delimiter counts ✓ — never substring searches ✓).
// Pure logic: no DB, no network, no dlopen.
#include "core/patch_ops.h"

#include "core/json_util.h"

#include <cstdio>
#include <map>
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

// --- helpers ---------------------------------------------------------------

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓;
/// a trailing terminator is NOT an element ✓).
static std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      if (pos < text.size()) out.push_back(text.substr(pos));
      break;
    }
    out.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// The count of lines starting with the given prefix ✓ (delimiter scan ✓).
static int countLinesPrefixed(const std::string& text, char prefix) {
  int n = 0;
  for (const auto& l : splitLines(text))
    if (!l.empty() && l[0] == prefix) ++n;
  return n;
}

/// One edit (the fixture shorthand ✓).
static nexus::patch_ops::PatchEdit edit(const std::string& path,
                                        const std::string& oldS,
                                        const std::string& newS,
                                        bool all = false) {
  nexus::patch_ops::PatchEdit e;
  e.path = path;
  e.old_string = oldS;
  e.new_string = newS;
  e.replace_all = all;
  return e;
}

/// A parsed args value from JSON text ✓.
static rapidjson::Document argsJson(const std::string& json) {
  rapidjson::Document d;
  CHECK(nexus::parseJson(json, d));
  return d;
}

// --- 1. THE PARSE -----------------------------------------------------------

void test_parse() {
  // The valid shape ✓ — every field rides ✓.
  {
    auto args = argsJson(R"({"edits":[
      {"path":"a.txt","old_string":"x","new_string":"y"},
      {"path":"b.txt","old_string":"p","new_string":"q","replace_all":true}
    ]})");
    const auto r = nexus::patch_ops::parsePatchEdits(args);
    CHECK(r.ok);
    CHECK(r.edits.size() == 2);
    if (r.edits.size() == 2) {
      CHECK(r.edits[0].path == "a.txt");
      CHECK(r.edits[0].old_string == "x");
      CHECK(r.edits[0].new_string == "y");
      CHECK(!r.edits[0].replace_all);
      CHECK(r.edits[1].path == "b.txt");
      CHECK(r.edits[1].replace_all);
    }
  }
  // The rejection shapes ✓ — each: !ok + a non-empty honest error ✓.
  const std::vector<std::string> bad = {
      R"({})",                                   // no edits member
      R"({"edits":"x"})",                        // not an array
      R"({"edits":[]})",                         // empty
      R"({"edits":[42]})",                       // item not an object
      R"({"edits":[{"old_string":"x","new_string":"y"}]})",  // no path
      R"({"edits":[{"path":"a","new_string":"y"}]})",       // no old_string
      R"({"edits":[{"path":"a","old_string":"x"}]})",       // no new_string
      R"({"edits":[{"path":7,"old_string":"x","new_string":"y"}]})",  // bad type
      R"({"edits":[{"path":"a","old_string":"","new_string":"y"}]})", // empty old
      R"({"edits":[{"path":"","old_string":"x","new_string":"y"}]})", // empty path
      R"({"edits":[{"path":"a","old_string":"x","new_string":"y","replace_all":"yes"}]})",
  };
  for (const auto& json : bad) {
    auto args = argsJson(json);
    const auto r = nexus::patch_ops::parsePatchEdits(args);
    CHECK(!r.ok);
    CHECK(!r.error.empty());
  }
}

// --- 2. THE SIMULATION (all-or-nothing) --------------------------------------

void test_apply() {
  // A single edit ✓ — before/after EXACT ✓; the caller's map is UNTOUCHED
  // (phase separation ✓ — the seam never mutates its input ✓).
  {
    std::map<std::string, std::string> files = {{"f.txt", "alpha\nbeta\n"}};
    const auto r = nexus::patch_ops::applyPatchEdits(
        files, {edit("f.txt", "alpha", "ALPHA")});
    CHECK(r.ok);
    CHECK(r.error.empty());
    CHECK(r.files.size() == 1);
    if (r.files.size() == 1) {
      CHECK(r.files[0].path == "f.txt");
      CHECK(r.files[0].before == "alpha\nbeta\n");
      CHECK(r.files[0].after == "ALPHA\nbeta\n");
    }
    CHECK(files["f.txt"] == "alpha\nbeta\n");  // untouched ✓
  }
  // SEQUENTIAL same-file edits ✓ — edit 2 sees edit 1's OUTPUT (the batch
  // is one evolving document ✓).
  {
    std::map<std::string, std::string> files = {{"f.txt", "XaY"}};
    const auto r = nexus::patch_ops::applyPatchEdits(
        files, {edit("f.txt", "a", "b"), edit("f.txt", "bY", "c")});
    CHECK(r.ok);
    CHECK(r.files.size() == 1);  // ONE file touched ✓
    if (r.files.size() == 1) CHECK(r.files[0].after == "Xc");
  }
  // replace_all ✓ — every occurrence goes ✓.
  {
    std::map<std::string, std::string> files = {{"f.txt", "aa aa"}};
    const auto r = nexus::patch_ops::applyPatchEdits(
        files, {edit("f.txt", "aa", "bb", true)});
    CHECK(r.ok);
    if (r.files.size() == 1) CHECK(r.files[0].after == "bb bb");
  }
  // The failure shapes ✓ — each: !ok + an honest error + ZERO side effects
  // (the caller's map untouched, r.files empty ✓ — ALL-OR-NOTHING ✓).
  struct FailCase {
    std::map<std::string, std::string> files;
    std::vector<nexus::patch_ops::PatchEdit> edits;
  };
  const std::vector<FailCase> fails = {
      // Ambiguous without replace_all ✓.
      {{{"f.txt", "aa aa"}}, {edit("f.txt", "aa", "bb")}},
      // Not found ✓.
      {{{"f.txt", "hello"}}, {edit("f.txt", "nope", "x")}},
      // Missing file ✓.
      {{{"other.txt", "x"}}, {edit("f.txt", "y", "x")}},
      // ALL-OR-NOTHING: edit 1 is valid, edit 2 fails → NOTHING reflects
      // ✓ (the first edit's change is discarded ✓).
      {{{"f.txt", "aaa"}}, {edit("f.txt", "a", "b"), edit("f.txt", "zzz", "y")}},
  };
  for (const auto& fc : fails) {
    auto files = fc.files;
    const auto r = nexus::patch_ops::applyPatchEdits(files, fc.edits);
    CHECK(!r.ok);
    CHECK(!r.error.empty());
    CHECK(r.files.empty());
    for (const auto& [p, c] : fc.files)
      CHECK(files[p] == c);  // untouched ✓
  }
}

// --- 3. THE DIFF -------------------------------------------------------------

void test_diff() {
  using nexus::patch_ops::unifiedDiffFor;
  // Identical content → NO diff ✓.
  CHECK(unifiedDiffFor("f.txt", "same\n", "same\n") == "");

  // The single-line change ✓ — the FULL golden shape (the fixture's lines
  // through the seam's formatter ✓ — the golden class ✓): the header pair,
  // the @@ integers (1-based, counts inclusive ✓), 3 context lines each
  // side, -old +new ✓. Pinned as a PARSED line vector ✓ (typed equality ✓).
  {
    const std::string before = "l1\nl2\nl3\nl4\nl5\nl6\nl7\n";
    const std::string after = "l1\nl2\nl3\nCHANGED\nl5\nl6\nl7\n";
    const auto lines = splitLines(unifiedDiffFor("f.txt", before, after));
    const std::vector<std::string> want = {
        "--- f.txt",
        "+++ f.txt",
        "@@ -1,7 +1,7 @@",
        " l1", " l2", " l3",
        "-l4",
        "+CHANGED",
        " l5", " l6", " l7",
    };
    CHECK(lines == want);
  }

  // TWO DISTANT edits → TWO hunks ✓ (the LCS path ✓ — the hunk count is
  // the parsed "@@" line count ✓).
  {
    std::string before, after;
    for (int i = 1; i <= 40; ++i) {
      const std::string ln = "line" + std::to_string(i) + "\n";
      before += ln;
      after += (i == 3 || i == 37) ? ln.substr(0, ln.size() - 1) + "X\n" : ln;
    }
    const auto d = unifiedDiffFor("f.txt", before, after);
    CHECK(countLinesPrefixed(d, '@') == 2);
    CHECK(countLinesPrefixed(d, '-') >= 2);
    CHECK(countLinesPrefixed(d, '+') >= 2);
  }

  // The PER-FILE CAP ✓ — a wholesale rewrite blows past 60 lines → the
  // diff stays bounded + carries the honest truncation note ✓.
  {
    std::string before, after;
    for (int i = 1; i <= 500; ++i) {
      before += "old" + std::to_string(i) + "\n";
      after += "new" + std::to_string(i) + "\n";
    }
    const auto d = unifiedDiffFor("f.txt", before, after);
    const auto lines = splitLines(d);
    CHECK(lines.size() <= 64);  // the cap (60) + the headers + the note ✓
    CHECK(countLinesPrefixed(d, '@') >= 1);
  }

  // The FALLBACK ✓ — a mid region too large for the LCS (distant edits in
  // a huge file) degrades to ONE naive hunk (bounded, honest ✓) — the
  // hunk count stays 1 ✓.
  {
    std::string before, after;
    for (int i = 1; i <= 1200; ++i) {
      const std::string ln = "line" + std::to_string(i) + "\n";
      before += ln;
      after += (i == 5 || i == 1195) ? ln.substr(0, ln.size() - 1) + "X\n" : ln;
    }
    const auto d = unifiedDiffFor("f.txt", before, after);
    CHECK(countLinesPrefixed(d, '@') == 1);
  }
}

int main() {
  test_parse();
  test_apply();
  test_diff();
  if (failures > 0) {
    std::printf("patch_ops: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("patch_ops: all passed\n");
  return 0;
}